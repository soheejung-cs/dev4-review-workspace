/*
 * CBRD-29028 -- histogram_builder.cpp / histogram_reader.cpp: the header field nonmcv_ndv_raw (@48, header 56 B).
 *
 *   HistogramBuilder::set_nonmcv_ndv_raw () + build () write it; when it is not set, build () writes the sum of the
 *   bucket NDVs added (a join then sees the bucket sum, as before).  HistogramReader::reset () reads it and
 *   nonmcv_distinct_for_join () returns min (it, the bucket NDV sum), the bucket sum when it is under 1.
 *   A blob written with the 48 B header of develop fails reset () (total size check): callers use default estimates.
 *
 * Real code: HistogramBuilder (histogram_builder.cpp, the TU), HistogramReader (histogram_reader.cpp #included),
 * byte_order.c.  Fakes: db_private_alloc/free/realloc (debug and release names) -> malloc/free/realloc.
 * Tags: [contract]. `develop` = holds at the base too; `head` = CBRD-29028 (fails or does not compile at base:
 * the head-only calls go through SFINAE helpers that report "absent").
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
#include "histogram_builder.hpp"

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

template <class B>
static auto
set_raw (B &b, std::int64_t v, int) -> decltype (b.set_nonmcv_ndv_raw (v), bool ())
{
  b.set_nonmcv_ndv_raw (v);
  return true;
}
template <class B>
static bool
set_raw (B &, std::int64_t, long)
{
  return false;
}

/* 3 MCVs, 4 buckets of NDV 10, 20, 30, 40 (sum 100) over a BIGINT column of 1000 rows */
static std::string
build (std::int64_t raw, bool *raw_set)
{
  hist::HistogramBuilder b;
  b.add_mcv ((std::int64_t) 5, 0.1);
  b.add_mcv ((std::int64_t) 50, 0.1);
  b.add_mcv ((std::int64_t) 500, 0.1);
  b.add ((std::int64_t) 100, 100, 10);
  b.add ((std::int64_t) 200, 300, 20);
  b.add ((std::int64_t) 300, 500, 30);
  b.add ((std::int64_t) 400, 700, 40);
  *raw_set = (raw >= 0) ? set_raw (b, raw, 0) : true;
  int len = 0;
  char *p = b.build (NULL, DB_TYPE_BIGINT, 1000, 0.0, 0, &len);
  REQUIRE (p != NULL);
  std::string s (p, (std::size_t) len);
  free (p);
  return s;
}

TEST_CASE ("CBRD-29028 H1 develop: round trip of the fields every revision has", "[contract]")
{
  bool set;
  const std::string s = build (-1, &set);
  hist::HistogramReader r;
  REQUIRE (r.reset (std::string_view (s)) == NO_ERROR);
  CHECK (r.mcv_count () == 3);
  CHECK (r.bucket_count () == 4);
  CHECK (r.nonmcv_distinct () == 100);
  CHECK (r.total_rows () == 1000);
  CHECK (r.bucket_cumulative (3) == 700);
}

TEST_CASE ("CBRD-29028 H2 head: header 56 B; raw unset -> the bucket NDV sum; join NDV = bucket sum", "[contract]")
{
  bool set;
  const std::string s = build (-1, &set);
  CHECK ((std::uint32_t) hist::HEADER_V2_SIZE == 56);
  CHECK (s.size () == 56 + 3 * 16 + 4 * 24);
  std::int64_t raw = -2;
  if (s.size () >= 56)
    {
      OR_GET_INT64 (s.data () + 48, &raw);
    }
  CHECK (raw == 100);
  hist::HistogramReader r;
  REQUIRE (r.reset (std::string_view (s)) == NO_ERROR);
  CHECK (join_ndv (r, 0) == 100);
}

TEST_CASE ("CBRD-29028 H3 head: raw under the sum is the join NDV, raw over or under 1 is not", "[contract]")
{
  for (std::int64_t raw : { (std::int64_t) 40, (std::int64_t) 250, (std::int64_t) 0 })
    {
      bool set;
      const std::string s = build (raw, &set);
      REQUIRE (set);
      hist::HistogramReader r;
      REQUIRE (r.reset (std::string_view (s)) == NO_ERROR);
      CHECK (r.nonmcv_distinct () == 100);	/* constant equality: unchanged */
      CHECK (join_ndv (r, 0) == ((raw >= 1 && raw < 100) ? raw : 100));
    }
}

TEST_CASE ("CBRD-29028 H4 head: a blob with the 48 B header is refused, not misread", "[contract]")
{
  bool set;
  const std::string s = build (-1, &set);
  REQUIRE (s.size () > 56);
  /* the develop layout: drop the 8 header bytes at @48 and fix total_size */
  std::string old = s.substr (0, 48) + s.substr (56);
  OR_PUT_INT (&old[24], (int) old.size ());
  hist::HistogramReader r;
  CHECK (r.reset (std::string_view (old)) != NO_ERROR);
}
