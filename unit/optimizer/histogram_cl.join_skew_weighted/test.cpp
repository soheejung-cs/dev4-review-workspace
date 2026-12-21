/*
 * CBRD-29029 -- histogram_cl.cpp (cs mode): the equality join selectivity with the non-MCV values weighted by rows.
 *
 *   HistogramReader::nonmcv_effective_distinct_for_join () = R^2 * ratio / sum_b rows_b^2 / ndv_b, cut to
 *   [1, nonmcv_distinct_for_join ()], where R = the non-MCV rows and ratio = nonmcv_distinct_for_join () /
 *   nonmcv_distinct () (the CBRD-29028 raw sum scales the bucket NDVs down by it).  It equals the uniform count when
 *   every bucket holds the same rows a value (Cauchy-Schwarz) and is smaller where the values are skewed.
 *   histogram_get_join_selectivity_weighted () divides by it (the planner); histogram_get_join_selectivity () keeps
 *   the count of values (qo_gbp_join_coverage ()).
 *
 * Real code and seam as in histogram_cl.join_ndv_raw (the blob writer, the seam and the nodes are copied from it).
 * At the base neither the reader method nor the weighted function exists: the method is reached through SFINAE and
 * the function through a weak declaration, so the [head] cases fail there and the [develop] cases pass on both.
 *
 * Tags: [contract].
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


/* ---------------------------------------------------------------- what exists only at the head */

void histogram_get_join_selectivity_weighted (PT_NODE *lhs, PT_NODE *rhs, double *selectivity, bool *success)
__attribute__ ((weak));

template <class R>
static auto
eff_ndv (const R &r, int) -> decltype (r.nonmcv_effective_distinct_for_join ())
{
  return r.nonmcv_effective_distinct_for_join ();
}

template <class R>
static double
eff_ndv (const R &, long)
{
  return -1.0;			/* absent at this revision */
}

static double
wjoin_sel (PT_NODE *a, PT_NODE *b, bool *ok)
{
  double sel = -1.0;
  *ok = false;
  if (histogram_get_join_selectivity_weighted == NULL)
    {
      return -1.0;		/* base */
    }
  histogram_get_join_selectivity_weighted (a, b, &sel, ok);
  return sel;
}

/* 10 buckets of 100000 rows: `heavy` of them hold 10 values each (10000 rows a value), the rest 10000 values each */
static blob::spec
skewed (int heavy, std::int64_t raw = -1)
{
  blob::spec s;
  s.total_rows = 1000000;
  for (int j = 1; j <= 10; j++)
    {
      s.buckets.emplace_back ((double) (100000 * j), (std::int64_t) 100000 * j, j <= heavy ? 10 : 10000);
    }
  s.raw = raw;
  return s;
}

/* ---------------------------------------------------------------- cases */

TEST_CASE ("CBRD-29029 W1 head: uniform buckets -- the weighted count is the uniform count, the two entries agree",
	   "[contract]")
{
  const std::string ab = blob::make (blob::uniform (1000000, 10, 100)), bb = blob::make (blob::uniform (1000000, 10, 30));
  CHECK (eff_ndv (reader_of (ab), 0) == Approx (1000.0).epsilon (1e-12));
  bool ok1, ok2;
  const double w = wjoin_sel (column ("a", ab), column ("b", bb), &ok1);
  const double u = join_sel (column ("a", ab), column ("b", bb), &ok2);
  REQUIRE ((ok1 && ok2));
  CHECK (w == Approx (u).epsilon (1e-12));
  CHECK (u == Approx (1.0 / 1000.0).epsilon (1e-12));
}

TEST_CASE ("CBRD-29029 W2 head: skew on the same values on both sides -- R^2 / sum rows^2/ndv", "[contract]")
{
  /* 5 heavy buckets: sum = 5 * 1e10 / 10 + 5 * 1e10 / 1e4 = 5.005e9, R = 1e6 -> 1e12 / 5.005e9 */
  const std::string ab = blob::make (skewed (5)), bb = blob::make (skewed (5));
  const double eff = 1e12 / 5.005e9;
  CHECK (reader_of (ab).nonmcv_distinct () == 50050);
  CHECK (eff_ndv (reader_of (ab), 0) == Approx (eff).epsilon (1e-12));
  bool ok;
  const double w = wjoin_sel (column ("a", ab), column ("b", bb), &ok);
  REQUIRE (ok);
  CHECK (w == Approx (1.0 / eff).epsilon (1e-12));	/* develop has only 1 / 50050 */
}

TEST_CASE ("CBRD-29029 W3 head: a raw sum below the scaled one scales the bucket NDVs by the same ratio",
	   "[contract]")
{
  /* raw 25025 = half of 50050 -> sum rows^2/(ndv/2) doubles -> the weighted count halves */
  const std::string ab = blob::make (skewed (5, 25025));
  CHECK (eff_ndv (reader_of (ab), 0) == Approx (1e12 / 5.005e9 / 2.0).epsilon (1e-12));
}

TEST_CASE ("CBRD-29029 W4 head: the weighted count never exceeds the uniform count and is at least 1", "[contract]")
{
  for (int heavy = 0; heavy <= 10; heavy++)
    {
      const std::string b = blob::make (skewed (heavy));
      hist::HistogramReader r = reader_of (b);
      const double e = eff_ndv (r, 0);
      CHECK (e >= 1.0);
      CHECK (e <= (double) r.nonmcv_distinct_for_join () + 1e-9);
    }
}

TEST_CASE ("CBRD-29029 W5 develop: histogram_get_join_selectivity keeps the count of values on skewed columns",
	   "[contract]")
{
  const std::string ab = blob::make (skewed (5)), bb = blob::make (skewed (5));
  bool ok;
  const double u = join_sel (column ("a", ab), column ("b", bb), &ok);
  REQUIRE (ok);
  CHECK (u == Approx (1.0 / 50050.0).epsilon (1e-12));
}

TEST_CASE ("CBRD-29029 W6 head: MCVs only (no buckets) -- the weighted entry equals the uniform one", "[contract]")
{
  blob::spec a, b;
  a.total_rows = b.total_rows = 1000;
  a.mcvs = { { 1.0, 0.6 }, { 2.0, 0.4 } };
  b.mcvs = { { 1.0, 0.5 }, { 3.0, 0.5 } };
  const std::string ab = blob::make (a), bb = blob::make (b);
  bool ok1, ok2;
  const double w = wjoin_sel (column ("a", ab), column ("b", bb), &ok1);
  const double u = join_sel (column ("a", ab), column ("b", bb), &ok2);
  REQUIRE ((ok1 && ok2));
  CHECK (w == Approx (u).epsilon (1e-12));
}
