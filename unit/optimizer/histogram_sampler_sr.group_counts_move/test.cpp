/*
 * CBRD-29129 -- histogram_sampler_sr.cpp group_counts () and histogram_bucketizer.hpp bucketize_sample () move the
 * sampled values instead of copying them. Contract: the groups and the bucket endpoints are the values a copy would
 * give, for strings longer than the small-string buffer (a move leaves the source empty), and group_counts () leaves
 * the sample empty.
 *
 * Real code: group_counts<std::string> (hooks.cpp wrapper), hist::bucketize_sample<std::string> (header).
 * Fakes: db_private_alloc/free/realloc (debug and release names) -> malloc/free/realloc.
 *
 * Tags: [contract]. `develop` in a name = holds at the base too; `head` = the CBRD-29129 behaviour.
 */
#include "catch.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string_view>
#include <variant>
#include <string>
#include <utility>
#include <vector>

#include "byte_order.c"
#include "histogram_reader.cpp"
#include "histogram_bucketizer.hpp"

std::vector<std::pair<std::string, std::int64_t>> unitseam_group_counts_str (std::vector<std::string> &samples);

extern "C"
{
  void *db_private_alloc_debug (THREAD_ENTRY *, size_t size, bool, const char *, int) { return malloc (size); }
  void db_private_free_debug (THREAD_ENTRY *, void *ptr, bool, const char *, int) { free (ptr); }
  void *db_private_realloc_debug (THREAD_ENTRY *, void *ptr, size_t size, bool, const char *, int) { return realloc (ptr, size); }
  void *db_private_alloc_release (THREAD_ENTRY *, size_t size, bool) { return malloc (size); }
  void db_private_free_release (THREAD_ENTRY *, void *ptr, bool) { free (ptr); }
  void *db_private_realloc_release (THREAD_ENTRY *, void *ptr, size_t size, bool) { return realloc (ptr, size); }
}

/* a 40-byte value: longer than the 15 bytes std::string keeps in itself */
static std::string
wide (int i)
{
  char buf[16];
  snprintf (buf, sizeof (buf), "%06d", i);
  return std::string (34, 'w') + buf;
}

/* n values 0..d-1, value i repeated (i % 3) + 1 times, in a scrambled order */
static std::vector<std::string>
sample (int d)
{
  std::vector<std::string> s;
  for (int i = 0; i < d; i++)
    {
      for (int k = 0; k <= i % 3; k++)
	{
	  s.push_back (wide ((i * 7919) % d));
	}
    }
  return s;
}

static std::vector<std::pair<std::string, std::int64_t>>
reference_groups (const std::vector<std::string> &s)
{
  std::map<std::string, std::int64_t> m;
  for (const auto &v : s)
    {
      m[v]++;
    }
  return std::vector<std::pair<std::string, std::int64_t>> (m.begin (), m.end ());
}

TEST_CASE ("CBRD-29129 G1 develop: group_counts gives each distinct wide value once, in order, with its count", "[contract]")
{
  std::vector<std::string> s = sample (500);
  const auto want = reference_groups (s);
  const auto got = unitseam_group_counts_str (s);
  REQUIRE (got == want);
}

TEST_CASE ("CBRD-29129 G2 develop: group_counts edges -- empty, one value, all the same, all distinct", "[contract]")
{
  std::vector<std::string> e;
  CHECK (unitseam_group_counts_str (e).empty ());

  std::vector<std::string> one { wide (1) };
  CHECK (unitseam_group_counts_str (one) == reference_groups ({ wide (1) }));

  std::vector<std::string> same (50, wide (7));
  const auto g = unitseam_group_counts_str (same);
  REQUIRE (g.size () == 1);
  CHECK (g[0].first == wide (7));
  CHECK (g[0].second == 50);

  std::vector<std::string> uni;
  for (int i = 99; i >= 0; i--)
    {
      uni.push_back (wide (i));
    }
  const auto want = reference_groups (uni);
  CHECK (unitseam_group_counts_str (uni) == want);
}

TEST_CASE ("CBRD-29129 G3 head: group_counts leaves the sample empty", "[contract]")
{
  std::vector<std::string> s = sample (100);
  (void) unitseam_group_counts_str (s);
  CHECK (s.empty ());
}

/* buckets a copy would give: same walk, endpoints copied */
static std::vector<std::pair<std::string, std::int64_t>>
reference_endpoints (std::vector<std::pair<std::string, std::int64_t>> vc, int max_buckets)
{
  std::sort (vc.begin (), vc.end ());
  std::int64_t total = 0;
  for (const auto &p : vc)
    {
      total += p.second;
    }
  std::int64_t cap = std::max<std::int64_t> (1, (total + max_buckets - 1) / max_buckets);
  std::vector<std::pair<std::string, std::int64_t>> r;
  std::int64_t run = 0, cur = -1;
  for (const auto &p : vc)
    {
      run += p.second;
      std::int64_t bid = (run - 1) / cap;
      if (r.empty () || bid != cur)
	{
	  r.emplace_back (p.first, p.second);
	  cur = bid;
	}
      else
	{
	  r.back ().first = p.first;
	  r.back ().second += p.second;
	}
    }
  return r;
}

TEST_CASE ("CBRD-29129 B1 develop: bucketize_sample endpoints of wide values are each bucket's largest value, passed by move or by copy", "[contract]")
{
  for (int max_buckets : { 1, 7, 300, 2000 })
    {
      std::vector<std::string> s = sample (600);
      auto vc = unitseam_group_counts_str (s);
      std::reverse (vc.begin (), vc.end ());	/* any order */
      const auto want = reference_endpoints (vc, max_buckets);

      const auto copy = vc;
      const auto by_copy = hist::bucketize_sample<std::string> (copy, max_buckets);
      const auto by_move = hist::bucketize_sample<std::string> (std::move (vc), max_buckets);

      INFO ("max_buckets " << max_buckets);
      REQUIRE (by_move.size () == want.size ());
      REQUIRE (by_copy.size () == want.size ());
      std::int64_t cum = 0;
      for (std::size_t i = 0; i < want.size (); i++)
	{
	  cum += want[i].second;
	  CHECK (by_move[i].endpoint == want[i].first);
	  CHECK (by_copy[i].endpoint == want[i].first);
	  CHECK (by_move[i].rows_in_bucket == want[i].second);
	  CHECK (by_move[i].cumulative == cum);
	}
      /* the caller's copy is untouched when passed by value */
      CHECK (copy.front ().first.size () == 40);
    }
}
