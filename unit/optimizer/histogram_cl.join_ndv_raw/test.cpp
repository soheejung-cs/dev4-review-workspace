/*
 * CBRD-29028 -- histogram_cl.cpp (cs mode): the non-MCV distinct count an equality join divides by.
 *
 *   CBRD-28765 (#9101) scales the bucket NDVs of a histogram so that they add up to the column's NDV (d_pop less
 *   the MCVs).  CBRD-29028 writes the sum of the bucket NDVs before the scaling into the blob header
 *   (HV2_NONMCV_NDV_RAW, @48, header 48 -> 56 B) and histogram_get_join_selectivity () divides by
 *   HistogramReader::nonmcv_distinct_for_join () = min (that sum, the scaled sum) -- the join keeps a sum scaled down
 *   and undoes a sum scaled up.  An equality to a constant (histogram_get_equal_selectivity) and the column NDV
 *   (histogram_get_column_ndv) keep the scaled sum.
 *
 * Real code: histogram_get_join_selectivity, histogram_get_equal_selectivity, histogram_get_column_ndv and what they
 * call in the TU (mcv_join_parts, histogram_key_kind_for_type, histogram_extract_key ...), HistogramReader
 * (histogram_reader.cpp compiled into this test, byte_order.c behind OR_GET_*).
 * Seam: histogram_init_reader_from_lhs (histogram_cl.cpp, TU static) -- its body minus the class-cache branch, which
 * runs only inside a bind fingerprint walk (bind_fp_active_statement != NULL; NULL here).
 *
 * Blobs are written here with the OR_* macros the builder uses, header size from hist::HEADER_V2_SIZE: at the base
 * (48 B) there is no raw field, at the head (56 B) the raw sum goes to @48.  Expected numbers come from the formula
 * in the function's comment, (1 - nullfrac1) (1 - nullfrac2) / max (nd1, nd2) with no MCVs, not from its code.
 *
 * Tags: [contract].  `develop` in a name = holds at the base too; `head` = the CBRD-29028 behaviour (fails at base).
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

/* ---------------------------------------------------------------- cases */

TEST_CASE ("CBRD-29028 J1 head: a sum scaled UP -- the join divides by the sum before the scaling", "[contract]")
{
  /* 10 buckets of 100 values = 1000 scaled; estimated 40 a bucket = 400 before (JOB movie_id kind) */
  blob::spec fk = blob::uniform (1000000, 10, 100);
  fk.raw = 400;
  blob::spec pk = blob::uniform (1000000, 10, 30);	/* 300, raw = sum */
  const std::string fkb = blob::make (fk), pkb = blob::make (pk);

  hist::HistogramReader r = reader_of (fkb);
  CHECK (r.nonmcv_distinct () == 1000);
  CHECK (join_ndv (r, 0) == 400);

  bool ok;
  const double sel = join_sel (column ("fk", fkb), column ("pk", pkb), &ok);
  REQUIRE (ok);
  CHECK (sel == Approx (1.0 / 400.0).epsilon (1e-12));	/* develop: 1 / 1000 */
}

TEST_CASE ("CBRD-29028 J2 develop: a sum scaled DOWN -- the join divides by the scaled sum", "[contract]")
{
  /* scaled 1000, estimated 3000 before (TPC-H l_orderkey kind): min keeps 1000 */
  blob::spec a = blob::uniform (1000000, 10, 100);
  a.raw = 3000;
  blob::spec b = blob::uniform (1000000, 10, 30);
  const std::string ab = blob::make (a), bb = blob::make (b);

  bool ok;
  const double sel = join_sel (column ("a", ab), column ("b", bb), &ok);
  REQUIRE (ok);
  CHECK (sel == Approx (1.0 / 1000.0).epsilon (1e-12));
  if (HEAD)
    {
      CHECK (join_ndv (reader_of (ab), 0) == 1000);
    }
}

TEST_CASE ("CBRD-29028 J3 develop: not scaled (raw == sum) or no raw (0) -- the bucket NDV sum", "[contract]")
{
  blob::spec same = blob::uniform (1000000, 10, 100);	/* raw = sum = 1000 */
  blob::spec zero = blob::uniform (1000000, 10, 100);
  zero.raw = 0;
  blob::spec small = blob::uniform (1000000, 10, 20);	/* 200 */
  const std::string sb = blob::make (same), zb = blob::make (zero), mb = blob::make (small);

  bool ok;
  CHECK (join_sel (column ("s", sb), column ("m", mb), &ok) == Approx (1.0 / 1000.0).epsilon (1e-12));
  CHECK (ok);
  CHECK (join_sel (column ("z", zb), column ("m", mb), &ok) == Approx (1.0 / 1000.0).epsilon (1e-12));
  CHECK (ok);
}

TEST_CASE ("CBRD-29028 J4 head: both sides scaled up -- max of the two raw sums, either argument order",
	   "[contract]")
{
  blob::spec a = blob::uniform (2000000, 10, 500);	/* 5000 scaled, raw 800 */
  a.raw = 800;
  blob::spec b = blob::uniform (1000000, 10, 300);	/* 3000 scaled, raw 1200 */
  b.raw = 1200;
  const std::string ab = blob::make (a), bb = blob::make (b);

  bool ok1, ok2;
  const double s1 = join_sel (column ("a", ab), column ("b", bb), &ok1);
  const double s2 = join_sel (column ("b", bb), column ("a", ab), &ok2);
  REQUIRE ((ok1 && ok2));
  CHECK (s1 == Approx (1.0 / 1200.0).epsilon (1e-12));	/* develop: 1 / 5000 */
  CHECK (s2 == Approx (s1).epsilon (1e-15));
}

TEST_CASE ("CBRD-29028 J5 head: with MCVs and NULLs -- the formula with nd = raw + nmcv", "[contract]")
{
  /* a: MCVs 1 (0.2) and 2 (0.1), nulls 0.1, buckets scaled 1000 / raw 250; b: MCV 1 (0.3), buckets 500 (raw = sum) */
  blob::spec a = blob::uniform (100000, 10, 100);
  a.mcvs = { { 1.0, 0.2 }, { 2.0, 0.1 } };
  a.null_freq = 0.1;
  a.raw = 250;
  blob::spec b = blob::uniform (100000, 10, 50);
  b.mcvs = { { 1.0, 0.3 } };
  const std::string ab = blob::make (a), bb = blob::make (b);

  /* the comment's formula, nd1 = 250 + 2, nd2 = 500 + 1 */
  const double nd1 = 252.0, nd2 = 501.0;
  const double match = 0.2 * 0.3, mf1 = 0.2, mf2 = 0.3, um1 = 0.1, um2 = 0.0;
  const double of1 = 1.0 - 0.1 - mf1 - um1, of2 = 1.0 - 0.0 - mf2 - um2;
  const double t1 = match + um1 * of2 / (nd2 - 1) + of1 * (of2 + um2) / (nd2 - 1);
  const double t2 = match + um2 * of1 / (nd1 - 2) + of2 * (of1 + um1) / (nd1 - 1);
  const double expect = std::min (t1, t2) / (1.0 - 0.1);

  bool ok;
  const double sel = join_sel (column ("a", ab), column ("b", bb), &ok);
  REQUIRE (ok);
  CHECK (sel == Approx (expect).epsilon (1e-12));
}

TEST_CASE ("CBRD-29028 J6 develop: an equality to a constant and the column NDV keep the scaled sum", "[contract]")
{
  blob::spec fk = blob::uniform (1000000, 10, 100);
  fk.raw = 400;
  const std::string fkb = blob::make (fk);
  PT_NODE *c = column ("fk", fkb);

  DB_VALUE v;
  db_make_bigint (&v, 12345);	/* a bucket value, no MCV */
  double sel = -1.0;
  bool ok = false;
  histogram_get_equal_selectivity (c, &v, &sel, &ok);
  REQUIRE (ok);
  CHECK (sel == Approx (1.0 / 1000.0).epsilon (1e-12));	/* rest 1.0 / scaled 1000, not / raw 400 */

  double ndv = -1.0;
  ok = false;
  histogram_get_column_ndv (c, &ndv, &ok);
  REQUIRE (ok);
  CHECK (ndv == Approx (1000.0));
}

TEST_CASE ("CBRD-29028 R1 head: a blob with the 48 B header of develop is refused -- the caller falls back",
	   "[contract]")
{
  blob::spec old = blob::uniform (1000000, 10, 100);
  old.header = 48;
  const std::string ob = blob::make (old);
  hist::HistogramReader r;
  CHECK (r.reset (std::string_view (ob)) != NO_ERROR);	/* develop: NO_ERROR */

  blob::spec other = blob::uniform (1000000, 10, 100);
  bool ok = true;
  double sel = -1.0;
  histogram_get_join_selectivity (column ("o", ob), column ("n", blob::make (other)), &sel, &ok);
  CHECK_FALSE (ok);
}
