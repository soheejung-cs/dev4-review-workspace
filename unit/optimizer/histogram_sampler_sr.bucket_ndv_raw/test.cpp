/*
 * CBRD-29028 -- histogram_sampler_sr.cpp build_blob () (server mode): the sum of the bucket NDVs before they are
 * scaled to the column's NDV goes to the blob header (@48), the bucket records keep the scaled NDVs.
 *
 * Samples are chosen so that the per-bucket estimator (stats_estimate_ndv_from_sample, statistics_ndv.c, linked for
 * real) has a closed answer:
 *   every sample value once   -> "unique-like", the estimate is the bucket's population rows (step 2);
 *   every sample value k > 1  -> "no singleton", the estimate is the bucket's sample distinct count (step 3).
 * So the raw sum is known without the code: all-once -> the non-MCV population rows; all-k -> the non-MCV sample
 * distinct values.
 *
 * Real code: build_blob<int64> (hooks.cpp wrapper), group_counts, bucketize_sample, estimate_ndv_from_grouped,
 * stats_estimate_ndv_from_sample, stats_analyze_mcv_list (statistics_ndv.c), HistogramBuilder (histogram_builder.cpp),
 * HistogramReader (histogram_reader.cpp #included), byte_order.c.
 * Fakes: db_private_alloc/free/realloc (debug and release names) -> malloc/free/realloc.
 *
 * Tags: [contract]. `develop` in a name = holds at the base too; `head` = the CBRD-29028 behaviour.
 */
#include "catch.hpp"

/* standard headers first: server-mode memory_wrapper.hpp (pulled in below) redefines new */
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "byte_order.c"
#include "histogram_reader.cpp"

#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <vector>

char *unitseam_build_blob_i64 (std::vector<std::int64_t> &samples, int max_buckets, std::int64_t n_total,
			       std::int64_t n_nn, int *blob_length, INT64 *out_ndv, INT64 ndv_hint);

extern "C"
{
  void *db_private_alloc_debug (THREAD_ENTRY *, size_t size, bool, const char *, int)
  {
    return malloc (size);
  }
  void db_private_free_debug (THREAD_ENTRY *, void *ptr, bool, const char *, int)
  {
    free (ptr);
  }
  void *db_private_realloc_debug (THREAD_ENTRY *, void *ptr, size_t size, bool, const char *, int)
  {
    return realloc (ptr, size);
  }
  void *db_private_alloc_release (THREAD_ENTRY *, size_t size, bool)
  {
    return malloc (size);
  }
  void db_private_free_release (THREAD_ENTRY *, void *ptr, bool)
  {
    free (ptr);
  }
  void *db_private_realloc_release (THREAD_ENTRY *, void *ptr, size_t size, bool)
  {
    return realloc (ptr, size);
  }
}

template <class R>
static auto
join_ndv (const R &r, int) -> decltype (r.nonmcv_distinct_for_join ())
{
  return r.nonmcv_distinct_for_join ();
}

template <class R>
static std::int64_t
join_ndv (const R &, long)
{
  return -1;
}

static const bool HEAD = (std::uint32_t) hist::HEADER_V2_SIZE >= 56;

struct built
{
  std::string bytes;
  INT64 ndv = 0;
  hist::HistogramReader r;
};

static void
build (built &b, std::vector<std::int64_t> s, std::int64_t n_nn, INT64 hint)
{
  int len = 0;
  char *p = unitseam_build_blob_i64 (s, 300, n_nn, n_nn, &len, &b.ndv, hint);
  REQUIRE (p != NULL);
  b.bytes.assign (p, (std::size_t) len);
  free (p);
  REQUIRE (b.r.reset (std::string_view (b.bytes)) == NO_ERROR);
}

static std::int64_t
raw_field (const built &b)
{
  std::int64_t v;
  OR_GET_INT64 (b.bytes.data () + 48, &v);
  return v;
}

/* 30000 sample rows, every value once, of a 60M-row column of 15M values (4 rows a value: l_orderkey kind) */
static std::vector<std::int64_t>
all_once ()
{
  std::vector<std::int64_t> s;
  for (std::int64_t i = 0; i < 30000; i++)
    {
      s.push_back (i * 2000 + 7);
    }
  return s;
}

/* 30000 sample rows, 3000 values 10 times each, of a 30M-row column of 2.5M values (a foreign key whose sample
 * repeats its parents: the JOB movie_id kind) */
static std::vector<std::int64_t>
all_ten ()
{
  std::vector<std::int64_t> s;
  for (std::int64_t i = 0; i < 3000; i++)
    {
      for (int k = 0; k < 10; k++)
	{
	  s.push_back (i * 997 + 3);
	}
    }
  return s;
}

TEST_CASE ("CBRD-29028 B1 develop: a sum over the target is scaled down to d_pop - MCVs", "[contract]")
{
  built b;
  build (b, all_once (), 60000000, 15000000);
  REQUIRE (b.r.mcv_count () == 0);
  /* the buckets hold the scaled NDVs (#9101): 15M within the bound rounding */
  CHECK (b.r.nonmcv_distinct () == Approx (15000000.0).epsilon (0.001));
}

TEST_CASE ("CBRD-29028 B2 head: a sum over the target -- raw is the rows, the join keeps the scaled sum",
	   "[contract]")
{
  REQUIRE (HEAD);
  built b;
  build (b, all_once (), 60000000, 15000000);
  /* every bucket estimate is its population rows: the raw sum is the non-null rows up to per-bucket rounding */
  CHECK (raw_field (b) == Approx (60000000.0).epsilon (0.0001));
  CHECK (join_ndv (b.r, 0) == b.r.nonmcv_distinct ());
}

TEST_CASE ("CBRD-29028 B3 develop: a sum under the target is scaled up toward d_pop - MCVs", "[contract]")
{
  built b;
  build (b, all_ten (), 30000000, 2500000);
  const double target = 2500000.0 - (double) b.r.mcv_count ();
  /* scaled up, each bucket no more than its rows (100 sample rows x 1000 = 100000 a bucket) */
  CHECK ((double) b.r.nonmcv_distinct () > 100000.0);
  CHECK ((double) b.r.nonmcv_distinct () <= target * 1.0001);
}

TEST_CASE ("CBRD-29028 B4 head: a sum under the target -- raw is the sample distinct, the join takes it",
	   "[contract]")
{
  REQUIRE (HEAD);
  built b;
  build (b, all_ten (), 30000000, 2500000);
  const std::int64_t nonmcv_sample_distinct = 3000 - (std::int64_t) b.r.mcv_count ();
  CHECK (raw_field (b) == nonmcv_sample_distinct);
  CHECK (join_ndv (b.r, 0) == nonmcv_sample_distinct);
  CHECK (join_ndv (b.r, 0) < b.r.nonmcv_distinct ());
}

TEST_CASE ("CBRD-29028 B5 head: a sum within the tolerance is left alone -- raw, scaled and join agree",
	   "[contract]")
{
  REQUIRE (HEAD);
  built b;
  build (b, all_ten (), 30000000, 3000);	/* d_pop = the sample distinct: target = 3000 - MCVs = the raw sum */
  const std::int64_t nonmcv_sample_distinct = 3000 - (std::int64_t) b.r.mcv_count ();
  CHECK (raw_field (b) == nonmcv_sample_distinct);
  CHECK (b.r.nonmcv_distinct () == nonmcv_sample_distinct);
  CHECK (join_ndv (b.r, 0) == nonmcv_sample_distinct);
}
