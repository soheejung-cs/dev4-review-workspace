/*
 * CBRD-29029 -- histogram_cl.cpp (cs mode): the rows of an equality join from the buckets of the two columns laid over
 * each other (histogram_get_join_selectivity_aligned ()).  Every case builds the two histograms from real values, so the
 * rows the join returns are counted and the estimate is compared with them.  histogram_get_join_selectivity () is the
 * uniform estimate and the lower bound.  The blob writer, the seam and the nodes are those of
 * histogram_cl.join_skew_weighted.  Tags: [contract].
 */
#include "catch.hpp"


#include "byte_order.c"
#include "histogram_reader.cpp"

#include "dbtype_def.h"
#include "dbtype.h"
#include "parser.h"
#include "parse_tree.h"
#include "object_representation.h"
#include "histogram_cl.hpp"

#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

/* ---------------------------------------------------------------- seam */

bool
histogram_init_reader_from_lhs (PT_NODE *lhs, hist::HistogramReader &reader)
{
  while (lhs != NULL && lhs->node_type == PT_DOT_)
    {
      lhs = lhs->info.dot.arg2;	/* pt_get_end_path_node (parser_support.c) */
    }
  if (lhs == NULL || lhs->node_type != PT_NAME)
    {
      return false;
    }
  DB_VALUE *histogram_value = lhs->info.name.histogram;
  if (histogram_value == NULL)
    {
      return false;
    }
  int length = 0;
  const char *p = db_get_bit (histogram_value, &length);
  if (p == NULL || length <= 0)
    {
      return false;
    }
  return reader.reset (std::string_view (p, static_cast<std::size_t> (length / 8))) == NO_ERROR;
}

/* parser_support.c pt_get_end_path_node () body */
PT_NODE *
pt_get_end_path_node (PT_NODE *node)
{
  while (node != NULL && node->node_type == PT_DOT_)
    {
      node = node->info.dot.arg2;
    }
  return node;
}

/* ---------------------------------------------------------------- reader access that exists only at the head */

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
  return -1;			/* absent at this revision */
}

static const bool HEAD = (std::uint32_t) hist::HEADER_V2_SIZE >= 56;

/* ---------------------------------------------------------------- HST2 blobs */

namespace blob
{
  const int MAGIC = 0, VERSION = 4, NMCV = 8, NBUCKETS = 12, STR_SIZE = 16, TYPE = 20, TOTAL_SIZE = 24,
	    PRECISION = 28, TOTAL_ROWS = 32, NULL_FREQ = 40, RAW = 48;
  const int MCV_REC = 16, BUCKET_REC = 24;

  struct spec
  {
    DB_TYPE type = DB_TYPE_BIGINT;
    std::vector<std::pair<double, double>> mcvs;	/* value, frequency over all rows; ascending */
    std::vector<std::tuple<double, std::int64_t, std::int64_t>> buckets;	/* hi, cumulative, approx_ndv */
    std::int64_t total_rows = 1000;
    double null_freq = 0.0;
    std::int64_t raw = -1;	/* header raw sum; -1 = the bucket NDV sum (what the builder writes unset) */
    int header = (int) hist::HEADER_V2_SIZE;
  };

  static void
  slot (char *at, double v)
  {
    std::int64_t i = (std::int64_t) v;
    OR_PUT_INT64 (at, &i);
  }

  static std::string
  make (const spec &s)
  {
    const std::size_t size = s.header + MCV_REC * s.mcvs.size () + BUCKET_REC * s.buckets.size ();
    std::string b (size, '\0');
    std::int64_t ndv_sum = 0;

    for (std::size_t i = 0; i < s.mcvs.size (); i++)
      {
	const std::size_t at = s.header + MCV_REC * i;
	slot (&b[at], s.mcvs[i].first);
	OR_PUT_DOUBLE (&b[at + 8], s.mcvs[i].second);
      }
    for (std::size_t j = 0; j < s.buckets.size (); j++)
      {
	const std::size_t at = s.header + MCV_REC * s.mcvs.size () + BUCKET_REC * j;
	std::int64_t cum = std::get<1> (s.buckets[j]), ndv = std::get<2> (s.buckets[j]);
	slot (&b[at], std::get<0> (s.buckets[j]));
	OR_PUT_INT64 (&b[at + 8], &cum);
	OR_PUT_INT64 (&b[at + 16], &ndv);
	ndv_sum += ndv;
      }
    memcpy (&b[MAGIC], "HST2", 4);
    OR_PUT_INT (&b[VERSION], 2);
    OR_PUT_INT (&b[NMCV], (int) s.mcvs.size ());
    OR_PUT_INT (&b[NBUCKETS], (int) s.buckets.size ());
    OR_PUT_INT (&b[STR_SIZE], 0);
    OR_PUT_INT (&b[TYPE], (int) s.type);
    OR_PUT_INT (&b[TOTAL_SIZE], (int) b.size ());
    OR_PUT_INT (&b[PRECISION], 0);
    std::int64_t rows = s.total_rows;
    OR_PUT_INT64 (&b[TOTAL_ROWS], &rows);
    OR_PUT_DOUBLE (&b[NULL_FREQ], s.null_freq);
    if (s.header >= 56)
      {
	std::int64_t raw = (s.raw < 0) ? ndv_sum : s.raw;
	OR_PUT_INT64 (&b[RAW], &raw);
      }
    return b;
  }

  /* `n` equal buckets over [1, rows], `ndv` distinct values each, no MCV */
  static spec
  uniform (std::int64_t rows, int n, std::int64_t ndv_each)
  {
    spec s;
    s.total_rows = rows;
    for (int j = 1; j <= n; j++)
      {
	s.buckets.emplace_back ((double) (rows / n * j), rows / n * j, ndv_each);
      }
    return s;
  }
}

/* ---------------------------------------------------------------- nodes */

static std::deque<std::string> g_bytes;

static PT_NODE *
column (const char *name, const std::string &bytes)
{
  PT_NODE *n = (PT_NODE *) calloc (1, sizeof (PT_NODE));
  n->node_type = PT_NAME;
  n->info.name.original = name;
  n->info.name.resolved = "t";
  n->info.name.spec_id = 0x1001;
  n->info.name.meta_class = PT_NORMAL;
  g_bytes.push_back (bytes);
  DB_VALUE *v = (DB_VALUE *) calloc (1, sizeof (DB_VALUE));
  v->domain.general_info.type = DB_TYPE_VARBIT;
  v->domain.general_info.is_null = 0;
  v->data.ch.info.style = MEDIUM_STRING;
  v->data.ch.medium.codeset = INTL_CODESET_RAW_BITS;
  v->data.ch.medium.size = (int) g_bytes.back ().size () * 8;
  v->data.ch.medium.buf = g_bytes.back ().data ();
  v->data.ch.medium.compressed_buf = NULL;
  v->data.ch.medium.compressed_size = DB_NOT_YET_COMPRESSED;
  n->info.name.histogram = v;
  return n;
}

static double
join_sel (PT_NODE *a, PT_NODE *b, bool *ok)
{
  double sel = -1.0;
  *ok = false;
  histogram_get_join_selectivity (a, b, &sel, ok);
  return sel;
}

static hist::HistogramReader
reader_of (const std::string &bytes)
{
  hist::HistogramReader r;
  REQUIRE (r.reset (std::string_view (bytes)) == NO_ERROR);
  return r;
}


/* ---------------------------------------------------------------- histograms of real values */
#include <cmath>
#include <map>

void histogram_get_join_selectivity_aligned (PT_NODE *lhs, PT_NODE *rhs, double *selectivity, bool *success)
__attribute__ ((weak));

typedef std::map<std::int64_t, std::int64_t> vals;	/* value -> rows */

static blob::spec
hist_of (const vals &v, int nb = 300, std::int64_t mcv_min = 0)
{
  blob::spec s;
  std::int64_t total = 0, rest = 0, cum = 0, in = 0, ndv = 0, last = 0;
  for (auto &p : v) { total += p.second; if (!(mcv_min > 0 && p.second >= mcv_min)) rest += p.second; }
  s.total_rows = total;
  const double per = (double) rest / nb;
  for (auto &p : v)
    {
      if (mcv_min > 0 && p.second >= mcv_min)
	{
	  s.mcvs.emplace_back ((double) p.first, (double) p.second / total);
	  continue;
	}
      cum += p.second; in += p.second; ndv++; last = p.first;
      if (in >= per) { s.buckets.emplace_back ((double) p.first, cum, ndv); in = 0; ndv = 0; }
    }
  if (ndv > 0) s.buckets.emplace_back ((double) last, cum, ndv);
  return s;
}

static double
rows_of (const vals &a, const vals &b)
{
  double n = 0;
  for (auto &p : a) { auto it = b.find (p.first); if (it != b.end ()) n += (double) p.second * it->second; }
  return n;
}

static double count_of (const vals &a) { double n = 0; for (auto &p : a) n += p.second; return n; }

struct est { double real, uniform, aligned; };
static est
run (const vals &a, const vals &b, int nb = 300, std::int64_t mcv_min = 0)
{
  PT_NODE *x = column ("a", blob::make (hist_of (a, nb, mcv_min))), *y = column ("b", blob::make (hist_of (b, nb, mcv_min)));
  bool ok = false;
  double sel = -1.0;
  est e;
  e.real = rows_of (a, b);
  const double n = count_of (a) * count_of (b);
  e.uniform = join_sel (x, y, &ok) * n;
  REQUIRE (ok);
  REQUIRE ((bool) (histogram_get_join_selectivity_aligned != NULL));
  histogram_get_join_selectivity_aligned (x, y, &sel, &ok);
  REQUIRE (ok);
  REQUIRE (std::isfinite (sel));
  e.aligned = sel * n;
  double back = -1.0;
  histogram_get_join_selectivity_aligned (y, x, &back, &ok);
  CHECK (back * n == Approx (e.aligned).epsilon (1e-9));	/* the order of the two sides does not matter */
  CHECK (e.aligned >= e.uniform * (1 - 1e-12));
  WARN ("real " << e.real << " uniform " << e.uniform << " aligned " << e.aligned);
  return e;
}

static vals
skew (std::int64_t from, std::int64_t to)	/* 22000 values, those in [from, to] with 50 rows */
{
  vals v;
  for (std::int64_t i = 1; i <= 22000; i++) v[i] = (i >= from && i <= to) ? 50 : 1;
  return v;
}
static vals every (int step, std::int64_t rows = 1) { vals v; for (std::int64_t i = step; i <= 22000; i += step) v[i] = rows; return v; }

TEST_CASE ("A1 both columns crowd on the same values: the rows the join returns", "[contract]")
{
  est e = run (skew (1, 2000), skew (1, 2000));
  CHECK (e.aligned == Approx (e.real).epsilon (0.02));
}
TEST_CASE ("A2 a skewed column and a key with some of its values: as the uniform estimate", "[contract]")
{
  for (int step : {4, 11, 44})
    {
      est e = run (skew (1, 2000), every (step));
      CHECK (e.aligned == Approx (e.uniform).epsilon (0.03));
      CHECK (e.aligned == Approx (e.real).epsilon (0.1));
    }
}
TEST_CASE ("A3 a skewed column and a key with all of its values: the rows of the column", "[contract]")
{
  est e = run (skew (1, 2000), every (1));
  CHECK (e.aligned == Approx (120000).epsilon (0.01));
}
TEST_CASE ("A4 columns that crowd on different values: not above the uniform estimate", "[contract]")
{
  est e = run (skew (1, 2000), skew (20001, 22000));
  CHECK (e.aligned == Approx (e.uniform));
}
TEST_CASE ("A5 a side that has only the heavy values", "[contract]")
{
  vals h;
  for (int i = 1; i <= 2000; i++) h[i] = 50;
  est e = run (skew (1, 2000), h);
  CHECK (e.aligned == Approx (e.real).epsilon (0.02));
}
TEST_CASE ("A6 the same rows for every value: the uniform estimate", "[contract]")
{
  est e = run (every (1, 6), every (1, 6));
  CHECK (e.aligned == e.uniform);	/* not a digit different: plans and answers stay */
  CHECK (e.aligned == Approx (e.real).epsilon (0.005));
}
TEST_CASE ("A7 no common range: the uniform estimate stands", "[contract]")
{
  vals a, b;
  for (int i = 1; i <= 1000; i++) { a[i] = 5; b[i + 100000] = 5; }
  est e = run (a, b);
  CHECK (e.aligned == Approx (e.uniform));
}
TEST_CASE ("A8 few buckets, one bucket and one value", "[contract]")
{
  vals one; one[7] = 1000;
  run (skew (1, 2000), skew (1, 2000), 1);
  run (skew (1, 2000), skew (1, 2000), 2);
  est e = run (one, one);
  CHECK (e.aligned == Approx (1000000.0).epsilon (0.001));
  run (one, skew (1, 2000));
}
TEST_CASE ("A9 with MCVs taken out of the buckets", "[contract]")
{
  vals v = skew (1, 2000);
  v[5000] = 3000; v[15000] = 2500;
  est e = run (v, v, 300, 1000);
  CHECK (e.aligned == Approx (e.real).epsilon (0.02));
}
TEST_CASE ("A10 random columns: at least the uniform estimate, never above every pair", "[contract]")
{
  unsigned x = 12345;
  auto rnd = [&x] (unsigned m) { x = x * 1103515245u + 12345u; return (x >> 8) % m; };
  for (int k = 0; k < 300; k++)
    {
      vals a, b;
      const int na = 1 + rnd (400), nb = 1 + rnd (400);
      for (int i = 0; i < na; i++) a[(std::int64_t) rnd (2000) - 1000] += 1 + (rnd (10) == 0 ? rnd (200) : rnd (3));
      for (int i = 0; i < nb; i++) b[(std::int64_t) rnd (3000) - 500] += 1 + (rnd (10) == 0 ? rnd (200) : rnd (3));
      PT_NODE *p = column ("a", blob::make (hist_of (a, 1 + rnd (50)))), *q = column ("b", blob::make (hist_of (b, 1 + rnd (50))));
      bool ok1, ok2; double s2 = -1; const double s1 = join_sel (p, q, &ok1);
      histogram_get_join_selectivity_aligned (p, q, &s2, &ok2);
      REQUIRE (ok1); REQUIRE (ok2);
      REQUIRE (s2 >= s1 * (1 - 1e-12)); REQUIRE (s2 <= 1.0);
    }
}
