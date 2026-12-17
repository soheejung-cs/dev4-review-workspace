/*
 * CBRD-29137 (PR#9323) -- histogram_sampler_sr.cpp (server mode): a string or bit string value whose histogram key is
 * longer than HISTOGRAM_MAX_SAMPLE_VALUE_BYTES (1024) is counted, not sampled; build_blob () counts the left-out
 * values in the MCV denominators and spreads them over the buckets so MCVs + buckets = the non-null rows.
 *
 * Real code: extract<std::string>, build_blob<std::string>, estimate_ndv_from_grouped, col_collector_t (feed,
 * merge_peers, too_wide_fraction) through hooks.cpp; group_counts, bucketize_sample, stats_estimate_ndv_from_sample,
 * stats_analyze_mcv_list (statistics_ndv.c), HistogramBuilder (histogram_builder.cpp), HistogramReader (#included),
 * merge_partition_samples, hyperloglog, string_key_size_for_column.
 * Fakes: db_private_alloc/free/realloc (debug and release names) -> malloc/free/realloc; db_value_domain_init -> the
 * type/precision/null part db_make_char/varchar/varbit need.
 *
 * Tags: [contract]. `head` = holds only with CBRD-29137 (base FAILs by design), `develop` = holds at the base too.
 */
#include "catch.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "byte_order.c"
#include "histogram_reader.cpp"
#include "dbtype.h"

extern int unitseam_max_sample_value_bytes;
bool unitseam_extract_str (const DB_VALUE *v, std::int64_t *too_wide, std::size_t *kept, std::uint64_t *seen);
char *unitseam_build_blob_str (std::vector<std::string> &samples, int max_buckets, std::int64_t n_total,
			       std::int64_t n_nn, double wide_frac, int *blob_length, INT64 *out_ndv, INT64 ndv_hint);
INT64 unitseam_ndv_grouped (std::int64_t total_sample, std::int64_t d_total, std::int64_t f1_total, std::int64_t n_nn,
			    double wide_frac);
double unitseam_wide_fraction (const std::vector<DB_VALUE *> &vals, int workers, std::int64_t *too_wide_rows,
			       std::int64_t *null_rows);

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

/* fake: db_make_char/varchar/varbit (dbtype_function.i, inline) call it -- only the part those types use
 * (db_macro.c db_value_domain_init, before its numeric/char switch) */
int
db_value_domain_init (DB_VALUE *value, const DB_TYPE type, const int precision, const int scale)
{
  value->data.ch.info.codeset = 0;
  value->domain.general_info.type = type;
  value->domain.numeric_info.precision = precision;
  value->domain.numeric_info.scale = scale;
  value->domain.numeric_info.is_value_negative = false;
  value->need_clear = false;
  value->domain.general_info.is_null = 1;
  return NO_ERROR;
}

static const bool HEAD = unitseam_max_sample_value_bytes == 1024;

struct ex
{
  bool ret;
  std::int64_t wide = 0;
  std::size_t kept = 0;
  std::uint64_t seen = 0;
};

static ex
run_extract (const DB_VALUE *v)
{
  ex e;
  e.ret = unitseam_extract_str (v, &e.wide, &e.kept, &e.seen);
  return e;
}

TEST_CASE ("CBRD-29137 E1 head: VARCHAR of 1024 bytes is sampled, 1025 bytes is counted and still non-null",
	   "[contract]")
{
  REQUIRE (HEAD);
  std::string s1024 (1024, 'x'), s1025 (1025, 'x');
  DB_VALUE v;
  db_make_varchar (&v, DB_MAX_VARCHAR_PRECISION, s1024.c_str (), (int) s1024.size (), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  ex a = run_extract (&v);
  CHECK (a.ret);
  CHECK (a.wide == 0);
  CHECK (a.kept == 1);
  db_make_varchar (&v, DB_MAX_VARCHAR_PRECISION, s1025.c_str (), (int) s1025.size (), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  ex b = run_extract (&v);
  CHECK (b.ret);		/* non-null: the caller does not count it in null_rows */
  CHECK (b.wide == 1);
  CHECK (b.kept == 0);
  CHECK (b.seen == 0);		/* not offered: the reservoir stays uniform over the values it can hold */
}

TEST_CASE ("CBRD-29137 E2 head: CHAR is measured after its trailing spaces -- 1100 bytes of which 100 spaces is kept",
	   "[contract]")
{
  REQUIRE (HEAD);
  std::string c = std::string (1000, 'c') + std::string (100, ' ');
  DB_VALUE v;
  db_make_char (&v, 1100, c.c_str (), (int) c.size (), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  ex a = run_extract (&v);
  CHECK (a.wide == 0);
  CHECK (a.kept == 1);
  std::string w = std::string (1025, 'c') + std::string (75, ' ');
  db_make_char (&v, 1100, w.c_str (), (int) w.size (), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  ex b = run_extract (&v);
  CHECK (b.wide == 1);
  CHECK (b.kept == 0);
}

TEST_CASE ("CBRD-29137 E3 head: BIT VARYING is measured in bytes ((bits + 7) / 8) -- 8192 bits kept, 8193 counted",
	   "[contract]")
{
  REQUIRE (HEAD);
  std::string bits (1100, '\xAB');
  DB_VALUE v;
  db_make_varbit (&v, DB_MAX_VARBIT_PRECISION, bits.data (), 8192);
  ex a = run_extract (&v);
  CHECK (a.wide == 0);
  CHECK (a.kept == 1);
  db_make_varbit (&v, DB_MAX_VARBIT_PRECISION, bits.data (), 8193);
  ex b = run_extract (&v);
  CHECK (b.wide == 1);
  CHECK (b.kept == 0);
}

struct built
{
  std::string bytes;
  INT64 ndv = 0;
  hist::HistogramReader r;
  bool ok = false;
};

static void
build (built &b, std::vector<std::string> s, std::int64_t n_total, std::int64_t n_nn, double wide_frac, INT64 hint)
{
  int len = 0;
  char *p = unitseam_build_blob_str (s, 300, n_total, n_nn, wide_frac, &len, &b.ndv, hint);
  REQUIRE (p != NULL);
  b.bytes.assign (p, (std::size_t) len);
  free (p);
  REQUIRE (b.r.reset (std::string_view (b.bytes)) == NO_ERROR);
  b.ok = true;
}

/* rows the blob accounts for: MCV frequencies (of all rows) times the rows, plus the last bucket's cumulative rows */
static double
accounted_rows (const built &b)
{
  double rows = b.r.mcv_total_frequency () * (double) b.r.total_rows ();
  if (b.r.bucket_count () > 0)
    {
      rows += (double) b.r.bucket_cumulative (b.r.bucket_count () - 1);
    }
  return rows;
}

/* a short-value sample: one hot value 3000 times, 4000 cold values once each */
static std::vector<std::string>
hot_and_cold ()
{
  std::vector<std::string> s;
  for (int i = 0; i < 3000; i++)
    {
      s.push_back ("hot");
    }
  for (int i = 0; i < 4000; i++)
    {
      char buf[16];
      snprintf (buf, sizeof (buf), "k%05d", i);
      s.push_back (buf);
    }
  return s;
}

TEST_CASE ("CBRD-29137 B1 head: 30% left out -- MCVs + buckets still sum to the non-null rows, the hot MCV is 70% of "
	   "its share", "[contract]")
{
  REQUIRE (HEAD);
  /* population 100000 rows, 10000 NULL, 90000 non-null of which 30% too wide; the sample holds the 70% short */
  built b;
  build (b, hot_and_cold (), 100000, 90000, 0.3, 40000);
  REQUIRE (b.r.mcv_count () >= 1);
  REQUIRE (b.r.bucket_count () >= 1);
  CHECK (accounted_rows (b) == Approx (90000.0).epsilon (0.001));
  /* 'hot' is 3000 of the 7000 short sample rows = 3000 / 10000 of the non-null rows once the left-out are put back */
  CHECK (b.r.mcv_total_frequency () * 100000.0 == Approx (90000.0 * 0.3).epsilon (0.01));
}

TEST_CASE ("CBRD-29137 B2 develop: nothing left out -- MCVs + buckets sum to the non-null rows", "[contract]")
{
  built b;
  if (!HEAD)
    {
      return;			/* the base has no wide_frac argument: B2 is the head's no-op guard */
    }
  build (b, hot_and_cold (), 100000, 90000, 0.0, 40000);
  CHECK (accounted_rows (b) == Approx (90000.0).epsilon (0.001));
  CHECK (b.r.mcv_total_frequency () * 100000.0 == Approx (90000.0 * 3000.0 / 7000.0).epsilon (0.01));
}

TEST_CASE ("CBRD-29137 B3 head: every sampled value an MCV -- the left-out rows stay outside the MCVs (no bucket)",
	   "[contract]")
{
  REQUIRE (HEAD);
  std::vector<std::string> s;
  for (int i = 0; i < 7000; i++)
    {
      s.push_back ("m" + std::to_string (i % 7));
    }
  built b;
  build (b, s, 10000, 10000, 0.3, 3007);
  CHECK (b.r.mcv_count () == 7);
  CHECK (b.r.bucket_count () == 0);
  CHECK (accounted_rows (b) == Approx (7000.0).epsilon (0.001));
}

TEST_CASE ("CBRD-29137 B4 head: every value left out -- an empty sample builds no MCV and no bucket", "[contract]")
{
  REQUIRE (HEAD);
  built b;
  build (b, {}, 5000, 4500, 1.0, 50);
  CHECK (b.r.mcv_count () == 0);
  CHECK (b.r.bucket_count () == 0);
  CHECK (b.r.total_rows () == 5000);
  CHECK (b.r.null_frequency () == Approx (0.1));
}

TEST_CASE ("CBRD-29137 N1 head: the sample NDV takes the left-out values as singletons; an empty sample is all distinct",
	   "[contract]")
{
  REQUIRE (HEAD);
  /* 7000 short values, 70 distinct each 100 times, of 1,000,000 non-null rows */
  const INT64 base = unitseam_ndv_grouped (7000, 70, 0, 1000000, 0.0);
  CHECK (base == 70);
  /* with 30% left out the estimator sees 3000 more singletons -> far more distinct values */
  const INT64 wide = unitseam_ndv_grouped (7000, 70, 0, 1000000, 0.3);
  CHECK (wide > 3070);
  CHECK (wide <= 1000000);
  CHECK (unitseam_ndv_grouped (0, 0, 0, 12345, 1.0) == 12345);
}

TEST_CASE ("CBRD-29137 M1 head: the parallel merge sums too_wide_rows and the offered values -- the same fraction as "
	   "one serial collector", "[contract]")
{
  REQUIRE (HEAD);
  std::vector<std::string> keep;
  std::vector<DB_VALUE> store (1000);
  std::vector<DB_VALUE *> vals;
  const std::string wide (1500, 'w');
  for (int i = 0; i < 1000; i++)
    {
      DB_VALUE *v = &store[i];
      if (i % 10 == 0)
	{
	  db_make_null (v);
	}
      else if (i % 4 == 0)
	{
	  db_make_varchar (v, DB_MAX_VARCHAR_PRECISION, wide.c_str (), (int) wide.size (), LANG_SYS_CODESET,
			   LANG_SYS_COLLATION);
	}
      else
	{
	  db_make_varchar (v, DB_MAX_VARCHAR_PRECISION, "s", 1, LANG_SYS_CODESET, LANG_SYS_COLLATION);
	}
      vals.push_back (v);
    }
  /* nulls: i % 10 == 0 -> 100; wide: i % 4 == 0 and i % 10 != 0 -> 250 - 50 = 200; short: 700 */
  std::int64_t w1 = 0, n1 = 0, w4 = 0, n4 = 0, w7 = 0, n7 = 0;
  const double f1 = unitseam_wide_fraction (vals, 1, &w1, &n1);
  const double f4 = unitseam_wide_fraction (vals, 4, &w4, &n4);
  const double f7 = unitseam_wide_fraction (vals, 7, &w7, &n7);
  CHECK (w1 == 200);
  CHECK (n1 == 100);
  CHECK (w4 == 200);
  CHECK (n4 == 100);
  CHECK (w7 == 200);
  CHECK (f1 == Approx (200.0 / 900.0));
  CHECK (f4 == Approx (f1));
  CHECK (f7 == Approx (f1));
}
