/*
 * PR#9294 (CBRD-29079) -- a NaN constant has no histogram key (src/optimizer/histogram/histogram_cl.cpp, cs mode).
 * histogram_extract_key () now ends with "kind dbl and std::isnan (key.dbl) -> false"; the FLOAT and MONETARY arms,
 * which returned true on their own, now break to reach it (DOUBLE already broke). A NaN probe interpolated to a NaN
 * selectivity that every caller would have had to catch.
 *
 *   key        DOUBLE / FLOAT / MONETARY NaN -> false; a finite value, +-0, the extremes and +-inf -> true with
 *              key.dbl the value (FLOAT widened); kinds that never reach the check (INTEGER, BIGINT through the same
 *              break, NUMERIC) keep their keys
 *   estimator  x > NaN and x = NaN on a DOUBLE column take no estimate (success false, the out value unwritten);
 *              a finite constant on the same blob is priced as before
 *
 * Every case is [contract]. At the base (71fa3bcf84) the NaN cases FAIL by behaviour (true, key.dbl NaN) -- the
 * change the PR intends; the controls PASS on both sides.
 * Real code: histogram_extract_key, the estimators, HistogramReader (histogram_reader.cpp compiled in).
 * Seam: histogram_init_reader_from_lhs (TU static) -- the fake of histogram_cl.null_probe (no class-cache branch).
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

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

bool unitseam_extract_key (const DB_VALUE *v, int column_type, int *kind, double *dbl, long long *i64);

enum
{
  K_INVALID = 0, K_I64 = 1, K_DBL = 2, K_STR = 3, K_U64 = 4
};

/* ---------------------------------------------------------------- seam */

/* histogram_cl.cpp histogram_init_reader_from_lhs, without the class-cache branch (as histogram_cl.null_probe) */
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

/* ---------------------------------------------------------------- HST2 blob (DOUBLE column) */

/* the builder's layout (histogram_builder.cpp write<> / write_value_slot / build), as in histogram_cl.null_probe:
 * header HEADER_V2_SIZE, MCV records (8 B value + f64 freq, ascending), bucket records (8 B hi + i64 cumulative +
 * i64 approx_ndv) */
namespace blob
{
  const int MAGIC = 0, VERSION = 4, NMCV = 8, NBUCKETS = 12, STR_SIZE = 16, TYPE = 20, TOTAL_SIZE = 24,
	    PRECISION = 28, TOTAL_ROWS = 32, NULL_FREQ = 40, HEADER = (int) hist::HEADER_V2_SIZE;
  const int MCV_REC = 16, BUCKET_REC = 24;

  /* 1000 rows of DOUBLE: MCV 5.0 (0.5), the other 500 rows in buckets (0,10] and (10,20], 250 each, ndv 50 each */
  static std::string
  make_double ()
  {
    std::vector<std::pair<double, double>> mcvs = { { 5.0, 0.5 } };
    std::vector<std::tuple<double, std::int64_t, std::int64_t>> buckets = { { 10.0, 250, 50 }, { 20.0, 500, 50 } };
    const std::size_t size = HEADER + MCV_REC * mcvs.size () + BUCKET_REC * buckets.size ();
    std::string b (size, '\0');

    for (std::size_t i = 0; i < mcvs.size (); i++)
      {
	const std::size_t at = HEADER + MCV_REC * i;
	OR_PUT_DOUBLE (&b[at], mcvs[i].first);
	OR_PUT_DOUBLE (&b[at + 8], mcvs[i].second);
      }
    for (std::size_t j = 0; j < buckets.size (); j++)
      {
	const std::size_t at = HEADER + MCV_REC * mcvs.size () + BUCKET_REC * j;
	std::int64_t cum = std::get<1> (buckets[j]), ndv = std::get<2> (buckets[j]);
	OR_PUT_DOUBLE (&b[at], std::get<0> (buckets[j]));
	OR_PUT_INT64 (&b[at + 8], &cum);
	OR_PUT_INT64 (&b[at + 16], &ndv);
      }
    memcpy (&b[MAGIC], "HST2", 4);
    OR_PUT_INT (&b[VERSION], 2);
    OR_PUT_INT (&b[NMCV], (int) mcvs.size ());
    OR_PUT_INT (&b[NBUCKETS], (int) buckets.size ());
    OR_PUT_INT (&b[STR_SIZE], 0);
    OR_PUT_INT (&b[TYPE], (int) DB_TYPE_DOUBLE);
    OR_PUT_INT (&b[TOTAL_SIZE], (int) b.size ());
    OR_PUT_INT (&b[PRECISION], 0);
    std::int64_t rows = 1000;
    OR_PUT_INT64 (&b[TOTAL_ROWS], &rows);
    OR_PUT_DOUBLE (&b[NULL_FREQ], 0.0);
    return b;
  }
}

static std::deque<std::string> g_bytes;

/* a column name node annotated with its histogram (qo_get_attr_info: a VARBIT DB_VALUE copy of the blob) */
static PT_NODE *
column (const std::string &bytes)
{
  PT_NODE *n = (PT_NODE *) calloc (1, sizeof (PT_NODE));
  n->node_type = PT_NAME;
  n->info.name.original = "x";
  n->info.name.resolved = "t";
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

/* ---------------------------------------------------------------- constants (db_make_* field by field) */

static DB_VALUE
dval (double x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = DB_TYPE_DOUBLE;	/* db_make_double: data.d */
  v.data.d = x;
  return v;
}

static DB_VALUE
fval (float x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = DB_TYPE_FLOAT;	/* db_make_float: data.f */
  v.data.f = x;
  return v;
}

static DB_VALUE
mval (double x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = DB_TYPE_MONETARY;	/* db_make_monetary: data.money.amount and a currency */
  v.data.money.amount = x;
  v.data.money.type = DB_CURRENCY_DOLLAR;	/* DB_CURRENCY_DEFAULT calls db_get_currency_default (); the key does not read it */
  return v;
}

static DB_VALUE
ival (int x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = DB_TYPE_INTEGER;
  v.data.i = x;
  return v;
}

static DB_VALUE
bival (DB_BIGINT x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = DB_TYPE_BIGINT;
  v.data.bigint = x;
  return v;
}

struct key_out
{
  bool ok;
  int kind;
  double dbl;
  long long i64;
};

static key_out
extract (const DB_VALUE &v, DB_TYPE column_type)
{
  key_out k = { false, -9, -42.0, -42 };
  k.ok = unitseam_extract_key (&v, (int) column_type, &k.kind, &k.dbl, &k.i64);
  return k;
}

static const double QNAN = std::numeric_limits<double>::quiet_NaN ();
static const double INF = std::numeric_limits<double>::infinity ();

/* ================================================================ key */

TEST_CASE ("PR9294 key: a NaN DOUBLE, FLOAT or MONETARY constant has no key (base: true with key.dbl NaN)",
	   "[contract][key]")
{
  const DB_VALUE vals[] = { dval (QNAN), dval (-QNAN), fval (std::numeric_limits<float>::quiet_NaN ()),
			    mval (QNAN)
			  };
  const DB_TYPE cols[] = { DB_TYPE_DOUBLE, DB_TYPE_DOUBLE, DB_TYPE_FLOAT, DB_TYPE_MONETARY };
  for (int i = 0; i < 4; i++)
    {
      INFO ("value #" << i << " type " << (int) vals[i].domain.general_info.type);
      CHECK_FALSE (extract (vals[i], cols[i]).ok);
    }
}

TEST_CASE ("PR9294 key: a NaN against another column type has no key either (the check reads the key, not the "
	   "column)", "[contract][key]")
{
  /* x_int > 'NaN double' -- the constant's arm decides the key kind; the column type only steers strings */
  CHECK_FALSE (extract (dval (QNAN), DB_TYPE_INTEGER).ok);
  CHECK_FALSE (extract (fval (std::numeric_limits<float>::signaling_NaN ()), DB_TYPE_DOUBLE).ok);
  CHECK_FALSE (extract (mval (-QNAN), DB_TYPE_DOUBLE).ok);
}

TEST_CASE ("PR9294 control: finite DOUBLE, FLOAT and MONETARY constants key on their value", "[contract][key]")
{
  key_out d = extract (dval (3.25), DB_TYPE_DOUBLE);
  key_out f = extract (fval (1.5f), DB_TYPE_FLOAT);
  key_out m = extract (mval (-1234.5), DB_TYPE_MONETARY);

  CHECK (d.ok);
  CHECK (d.kind == K_DBL);
  CHECK (d.dbl == 3.25);
  CHECK (f.ok);
  CHECK (f.kind == K_DBL);
  CHECK (f.dbl == 1.5);
  CHECK (m.ok);
  CHECK (m.kind == K_DBL);
  CHECK (m.dbl == -1234.5);
}

TEST_CASE ("PR9294 boundary: +-0, the extremes, a subnormal and +-inf are keys, not dropped with NaN",
	   "[contract][key]")
{
  const double dvals[] = { 0.0, -0.0, DBL_MAX, -DBL_MAX, DBL_MIN, 4.9e-324, INF, -INF };
  for (double x : dvals)
    {
      INFO ("double " << x);
      key_out d = extract (dval (x), DB_TYPE_DOUBLE);
      CHECK (d.ok);
      CHECK (d.kind == K_DBL);
      CHECK ((d.dbl == x && std::signbit (d.dbl) == std::signbit (x)));
      key_out m = extract (mval (x), DB_TYPE_MONETARY);
      CHECK (m.ok);
      CHECK (m.dbl == x);
    }
  const float fvals[] = { FLT_MAX, -FLT_MAX, FLT_MIN, std::numeric_limits<float>::infinity (),
			  -std::numeric_limits<float>::infinity ()
			};
  for (float x : fvals)
    {
      INFO ("float " << x);
      key_out f = extract (fval (x), DB_TYPE_FLOAT);
      CHECK (f.ok);
      CHECK (f.kind == K_DBL);
      CHECK (f.dbl == static_cast<double> (x));	/* widened, not rounded */
    }
}

TEST_CASE ("PR9294 boundary: kinds that never reach the NaN check keep their keys -- INTEGER returns in its arm, "
	   "BIGINT breaks to the same tail as DOUBLE", "[contract][key]")
{
  key_out i = extract (ival (-7), DB_TYPE_INTEGER);
  key_out b = extract (bival (INT64_MIN), DB_TYPE_BIGINT);
  key_out b2 = extract (bival (INT64_MAX), DB_TYPE_DOUBLE);

  CHECK (i.ok);
  CHECK (i.kind == K_I64);
  CHECK (i.i64 == -7);
  CHECK (b.ok);
  CHECK (b.kind == K_I64);
  CHECK (b.i64 == INT64_MIN);
  CHECK (b2.ok);
  CHECK (b2.kind == K_I64);
  CHECK (b2.i64 == INT64_MAX);
}

/* ================================================================ estimator (what a caller sees) */

struct probe
{
  bool ok;
  double sel;
};

static probe
gt (PT_NODE *lhs, DB_VALUE v)
{
  probe p = { true, -42.0 };
  histogram_get_comp_selectivity (lhs, &v, true, false, &p.sel, &p.ok);
  return p;
}

static probe
lt (PT_NODE *lhs, DB_VALUE v)
{
  probe p = { true, -42.0 };
  histogram_get_comp_selectivity (lhs, &v, false, false, &p.sel, &p.ok);
  return p;
}

static probe
cmp (PT_NODE *lhs, DB_VALUE v, bool is_ge, bool include_equal)
{
  probe p = { true, -42.0 };
  histogram_get_comp_selectivity (lhs, &v, is_ge, include_equal, &p.sel, &p.ok);
  return p;
}

static probe
eq (PT_NODE *lhs, DB_VALUE v)
{
  probe p = { true, -42.0 };
  histogram_get_equal_selectivity (lhs, &v, &p.sel, &p.ok);
  return p;
}

TEST_CASE ("PR9294 estimator: x > NaN and x = NaN on a DOUBLE column take no estimate (base: success with a NaN "
	   "or a made-up selectivity)", "[contract][estimator]")
{
  PT_NODE *x = column (blob::make_double ());
  const DB_VALUE nans[] = { dval (QNAN), fval (std::numeric_limits<float>::quiet_NaN ()), mval (QNAN) };
  for (const DB_VALUE &v : nans)
    {
      INFO ("type " << (int) v.domain.general_info.type);
      probe g = gt (x, v);
      CAPTURE (g.sel);
      CHECK_FALSE (g.ok);
      CHECK (g.sel == -42.0);
      probe e = eq (x, v);
      CAPTURE (e.sel);
      CHECK_FALSE (e.ok);
      CHECK (e.sel == -42.0);
    }
}

TEST_CASE ("PR9294 control: on the same blob a finite constant is priced -- the MCV, x > 20 at the floor "
	   "1/total_rows, x > -1 and x > -DBL_MAX everything", "[contract][estimator]")
{
  PT_NODE *x = column (blob::make_double ());
  probe mcv = eq (x, dval (5.0));
  probe top = gt (x, dval (20.0));
  probe bottom = gt (x, dval (-1.0));
  probe far = gt (x, dval (-DBL_MAX));

  CHECK (mcv.ok);
  CHECK (mcv.sel == Approx (0.5).epsilon (1e-12));
  CHECK (top.ok);
  CHECK (top.sel == Approx (1.0 / 1000).epsilon (1e-12));	/* past the top: the out-of-range floor */
  CHECK (bottom.ok);
  CHECK (bottom.sel == Approx (1.0).epsilon (1e-9));
  CHECK (far.ok);
  CHECK (far.sel == Approx (1.0).epsilon (1e-9));
}

TEST_CASE ("PR9294 boundary: +inf keeps its key -- x > +inf is the floor 1/total_rows, x < +inf everything, "
	   "x = +inf and x = -inf are numbers in [0, 1]", "[contract][estimator]")
{
  PT_NODE *x = column (blob::make_double ());
  probe gt_hi = gt (x, dval (INF));
  probe lt_hi = lt (x, dval (INF));
  probe eq_hi = eq (x, dval (INF));
  probe eq_lo = eq (x, dval (-INF));

  CAPTURE (gt_hi.sel, lt_hi.sel, eq_hi.sel, eq_lo.sel);
  CHECK (gt_hi.ok);
  CHECK (gt_hi.sel == Approx (1.0 / 1000).epsilon (1e-12));
  CHECK (lt_hi.ok);
  CHECK (lt_hi.sel == Approx (1.0).epsilon (1e-9));
  CHECK (eq_hi.ok);
  CHECK ((eq_hi.sel >= 0.0 && eq_hi.sel <= 1.0));
  CHECK (eq_lo.ok);
  CHECK ((eq_lo.sel >= 0.0 && eq_lo.sel <= 1.0));
}

/* -inf in a range probe: comp_parts () finds bucket 0, and with two or more buckets mirrors the second bucket's width
 * below the first: q = numeric_domain_frac_dbl_lt (v, hi2, hi) = (hi - v) / (hi2 - v) = inf / inf = NaN; q >= 0.5 is
 * false for NaN and clamp01 (NaN) passes NaN through, so f = NaN and nonmcv_le_rows = NaN. The "<" side survives
 * (nonmcv_lt_rows = (NaN > eq_rows) ? ... : 0.0), the "<=" side does not: x > -inf (1 - nullfrac - f_le) and
 * x <= -inf (f_le) come out NaN, and the selectivity's three clamps (< 0, > 1, <= 0) are false for NaN -- success
 * with a NaN selectivity, the very output the PR's key check is there to stop. A JDBC
 * setDouble (Double.NEGATIVE_INFINITY) reaches it the way setDouble (Double.NaN) reaches the NaN case. */
TEST_CASE ("PR9294 O1: x > -inf and x <= -inf (a DOUBLE, FLOAT or MONETARY -inf) on a DOUBLE column of two or more "
	   "buckets succeed with a NaN selectivity -- the key check stops NaN constants, not the NaN that -inf "
	   "interpolates to (PASS = defect present)", "[defect][estimator]")
{
  PT_NODE *x = column (blob::make_double ());
  const DB_VALUE lows[] = { dval (-INF), fval (-std::numeric_limits<float>::infinity ()), mval (-INF) };
  for (const DB_VALUE &v : lows)
    {
      INFO ("type " << (int) v.domain.general_info.type);
      probe g = cmp (x, v, true, false), le = cmp (x, v, false, true);
      CHECK (g.ok);
      CHECK (std::isnan (g.sel));
      CHECK (le.ok);
      CHECK (std::isnan (le.sel));
    }
}
