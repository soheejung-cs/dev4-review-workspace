/*
 * PR#8911 (CBRD-28239) -- a NULL constant has no histogram key (src/optimizer/histogram/histogram_cl.cpp,
 * cs mode). A host variable a compilation has no value of is a NULL that carries the type of the value to
 * come (db_vdb.c db_bind_value_types (): db_value_domain_init, is_null set, payload zero). Before the PR
 * histogram_extract_key () read that payload as the value 0, so "x = ?" was priced by the frequency of 0.
 *
 *   histogram_get_equal_selectivity   a typed NULL fails (success false, estimate unwritten): the caller
 *                                     (qo_equal_selectivity) takes 1/NDV.
 *   histogram_get_comp_selectivity    a typed NULL fails: the caller takes DEFAULT_COMP_SELECTIVITY.
 *   histogram_get_equal_selectivity_sum  unchanged: NULL values were skipped before the probe already.
 *   a bound value                     unchanged: probed as before.
 *
 * Real code: histogram_extract_key, the estimators, HistogramReader (histogram_reader.cpp compiled in).
 * Seam: histogram_init_reader_from_lhs (TU static) -- same fake as histogram_cl.equal_selectivity_sum.
 * Every case is [contract]: at the base (fd397a53e) the typed-NULL cases FAIL (the PR's defect), the
 * controls PASS at both. Expected numbers come from the blob spec written here, not from the code.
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

static int g_opens;		/* histogram_init_reader_from_lhs calls */

/* histogram_cl.cpp:724 histogram_init_reader_from_lhs, without the class-cache branch (see the header) */
bool
histogram_init_reader_from_lhs (PT_NODE *lhs, hist::HistogramReader &reader)
{
  g_opens++;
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

/* ---------------------------------------------------------------- HST2 blobs */

/* written with the OR_* macros the builder uses (histogram_builder.cpp write<> / write_value_slot / build):
 * header 48 B, MCV records (8 B value slot + f64 freq, ascending), bucket records (8 B hi + i64 cumulative +
 * i64 approx_ndv). Numeric columns only: no string blob. */
namespace blob
{
  const int MAGIC = 0, VERSION = 4, NMCV = 8, NBUCKETS = 12, STR_SIZE = 16, TYPE = 20, TOTAL_SIZE = 24,
	    PRECISION = 28, TOTAL_ROWS = 32, NULL_FREQ = 40, HEADER = (int) hist::HEADER_V2_SIZE;	/* 48 B, 56 B from CBRD-29028 */
  const int MCV_REC = 16, BUCKET_REC = 24;

  struct spec
  {
    DB_TYPE type = DB_TYPE_INTEGER;
    std::vector<std::pair<double, double>> mcvs;	/* value, frequency over all rows; ascending */
    std::vector<std::tuple<double, std::int64_t, std::int64_t>> buckets;	/* hi, cumulative, approx_ndv */
    std::int64_t total_rows = 1000;
    double null_freq = 0.0;
  };

  static void
  slot (char *at, DB_TYPE type, double v)
  {
    if (type == DB_TYPE_DOUBLE || type == DB_TYPE_FLOAT || type == DB_TYPE_NUMERIC || type == DB_TYPE_MONETARY)
      {
	OR_PUT_DOUBLE (at, v);
      }
    else
      {
	std::int64_t i = (std::int64_t) v;
	OR_PUT_INT64 (at, &i);
      }
  }

  static std::string
  make (const spec &s)
  {
    const std::size_t size = HEADER + MCV_REC * s.mcvs.size () + BUCKET_REC * s.buckets.size ();
    std::string b (size, '\0');

    for (std::size_t i = 0; i < s.mcvs.size (); i++)
      {
	const std::size_t at = HEADER + MCV_REC * i;
	slot (&b[at], s.type, s.mcvs[i].first);
	OR_PUT_DOUBLE (&b[at + 8], s.mcvs[i].second);
      }
    for (std::size_t j = 0; j < s.buckets.size (); j++)
      {
	const std::size_t at = HEADER + MCV_REC * s.mcvs.size () + BUCKET_REC * j;
	std::int64_t cum = std::get<1> (s.buckets[j]), ndv = std::get<2> (s.buckets[j]);
	slot (&b[at], s.type, std::get<0> (s.buckets[j]));
	OR_PUT_INT64 (&b[at + 8], &cum);
	OR_PUT_INT64 (&b[at + 16], &ndv);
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
    return b;
  }

  /* histogram_equal_selectivity_with_reader's formula over the spec: an MCV's frequency, else the
   * residual mass (1 - SUM mcv - null) over the non-MCV distinct values (1 / total_rows when there are
   * none); then divided by the non-null fraction, clamped to [0, 1], 0 lifted to 1 / total_rows */
  static double
  oracle (const spec &s, double v)
  {
    double sum_mcv = 0.0, sel = -1.0;
    std::int64_t ndv = 0;

    for (const auto &m : s.mcvs)
      {
	sum_mcv += m.second;
      }
    for (const auto &bk : s.buckets)
      {
	ndv += std::get<2> (bk);
      }
    for (const auto &m : s.mcvs)
      {
	if (m.first == v)
	  {
	    sel = m.second;
	  }
      }
    if (sel < 0.0)
      {
	double rest = 1.0 - sum_mcv - s.null_freq;
	if (rest < 0.0)
	  {
	    rest = 0.0;
	  }
	sel = (ndv >= 1) ? rest / (double) ndv : 1.0 / (double) s.total_rows;
      }
    const double nonnull = 1.0 - s.null_freq;
    if (nonnull > 1e-9)
      {
	sel /= nonnull;
      }
    if (sel < 0.0)
      {
	sel = 0.0;
      }
    if (sel > 1.0)
      {
	sel = 1.0;
      }
    if (sel <= 0.0)
      {
	sel = 1.0 / (double) s.total_rows;
      }
    return sel;
  }
}

/* ---------------------------------------------------------------- columns and constants */

static std::deque<std::string> g_bytes;	/* blob storage (stable addresses) */
static std::deque<std::string> g_text;	/* string constant storage */

/* a column name node the optimizer annotated with its histogram (query_graph.c qo_get_attr_info: a
 * VARBIT DB_VALUE copy of the blob); `bytes` empty = no histogram (annotation NULL) */
static PT_NODE *
column (const char *name, const std::string &bytes)
{
  PT_NODE *n = (PT_NODE *) calloc (1, sizeof (PT_NODE));
  n->node_type = PT_NAME;
  n->info.name.original = name;
  n->info.name.resolved = "t";
  if (!bytes.empty ())
    {
      g_bytes.push_back (bytes);
      DB_VALUE *v = (DB_VALUE *) calloc (1, sizeof (DB_VALUE));
      /* db_make_varbit (v, len * 8, buf, len * 8), field by field (dbtype_function.i db_make_db_char) */
      v->domain.general_info.type = DB_TYPE_VARBIT;
      v->domain.general_info.is_null = 0;
      v->data.ch.info.style = MEDIUM_STRING;
      v->data.ch.medium.codeset = INTL_CODESET_RAW_BITS;
      v->data.ch.medium.size = (int) g_bytes.back ().size () * 8;
      v->data.ch.medium.buf = g_bytes.back ().data ();
      v->data.ch.medium.compressed_buf = NULL;
      v->data.ch.medium.compressed_size = DB_NOT_YET_COMPRESSED;
      n->info.name.histogram = v;
    }
  return n;
}

static DB_VALUE
ival (int x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  db_make_int (&v, x);
  return v;
}

static DB_VALUE
bival (DB_BIGINT x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  db_make_bigint (&v, x);
  return v;
}

static DB_VALUE
dval (double x)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  db_make_double (&v, x);
  return v;
}

static DB_VALUE
nullv ()
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  db_make_null (&v);
  return v;
}

/* a VARCHAR constant: db_value_domain_init + db_make_db_char, field by field */
static DB_VALUE
sval (const char *s)
{
  DB_VALUE v;
  g_text.push_back (s);
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = DB_TYPE_STRING;
  v.domain.char_info.length = 10;
  v.domain.char_info.collation_id = LANG_COLL_ISO_BINARY;
  v.domain.general_info.is_null = 0;
  v.data.ch.info.style = MEDIUM_STRING;
  v.data.ch.medium.codeset = INTL_CODESET_ISO88591;
  v.data.ch.medium.size = (int) g_text.back ().size ();
  v.data.ch.medium.buf = g_text.back ().data ();
  v.data.ch.medium.compressed_buf = NULL;
  v.data.ch.medium.compressed_size = DB_NOT_YET_COMPRESSED;
  v.data.ch.medium.length = -1;
  return v;
}

/* a host variable compiled without a value: db_bind_value_types () -> db_value_domain_init (hv, type, ...)
 * leaves is_null set and the payload zero (field by field: domain type, is_null 1, data zeroed) */
static DB_VALUE
typed_null (DB_TYPE type)
{
  DB_VALUE v;
  memset (&v, 0, sizeof (v));
  v.domain.general_info.type = type;
  v.domain.general_info.is_null = 1;
  return v;
}

/* the PR body's table: 2000 rows, x = 0 on 1 row and x = 2 on 1999 rows (NDV 2, both MCVs) */
static blob::spec
spec_x (DB_TYPE type)
{
  blob::spec s;
  s.type = type;
  s.total_rows = 2000;
  s.mcvs = { { 0, 1.0 / 2000 }, { 2, 1999.0 / 2000 } };
  return s;
}

struct probe
{
  bool ok;
  double sel;
};

static probe
eq (PT_NODE *lhs, DB_VALUE *v)
{
  probe p = { true, -42.0 };
  histogram_get_equal_selectivity (lhs, v, &p.sel, &p.ok);
  return p;
}

static probe
gt (PT_NODE *lhs, DB_VALUE *v)
{
  probe p = { true, -42.0 };
  histogram_get_comp_selectivity (lhs, v, true, false, &p.sel, &p.ok);
  return p;
}

TEST_CASE ("PR8911 eq: a host variable without a value (a typed NULL) has no key -- no estimate, not the frequency "
	   "of 0 (base: 1/2000)", "[contract][eq]")
{
  PT_NODE *x = column ("x", blob::make (spec_x (DB_TYPE_INTEGER)));
  DB_VALUE hv = typed_null (DB_TYPE_INTEGER);
  probe p = eq (x, &hv);
  CHECK_FALSE (p.ok);
  CHECK (p.sel == -42.0);
}

TEST_CASE ("PR8911 comp: x > a typed NULL has no estimate (base: everything above 0, 1999/2000)", "[contract][comp]")
{
  PT_NODE *x = column ("x", blob::make (spec_x (DB_TYPE_INTEGER)));
  DB_VALUE hv = typed_null (DB_TYPE_INTEGER);
  probe p = gt (x, &hv);
  CHECK_FALSE (p.ok);
  CHECK (p.sel == -42.0);
}

TEST_CASE ("PR8911 boundary: every numeric and date kind the key reads from the payload -- SHORT, BIGINT, DOUBLE, "
	   "FLOAT, MONETARY against their column, DATE against a DATE column -- fails as a typed NULL",
	   "[contract][eq]")
{
  for (DB_TYPE t : { DB_TYPE_SHORT, DB_TYPE_BIGINT, DB_TYPE_DOUBLE, DB_TYPE_FLOAT,
		     DB_TYPE_MONETARY, DB_TYPE_DATE })
    {
      INFO ("type " << (int) t);
      DB_TYPE col = (t == DB_TYPE_SHORT) ? DB_TYPE_INTEGER
		    : (t == DB_TYPE_FLOAT || t == DB_TYPE_MONETARY) ? DB_TYPE_DOUBLE : t;
      PT_NODE *x = column ("x", blob::make (spec_x (col)));
      DB_VALUE hv = typed_null (t);
      CHECK_FALSE (eq (x, &hv).ok);
      CHECK_FALSE (gt (x, &hv).ok);
    }
}

TEST_CASE ("PR8911 control: a bound value is probed as before -- x = 2 is 1999/2000, x = 0 is 1/2000, x > 0 "
	   "keeps the 2s", "[contract][eq]")
{
  const blob::spec s = spec_x (DB_TYPE_INTEGER);
  PT_NODE *x = column ("x", blob::make (s));
  DB_VALUE two = ival (2), zero = ival (0);
  probe p2 = eq (x, &two), p0 = eq (x, &zero), g0 = gt (x, &zero);
  CHECK (p2.ok);
  CHECK (p2.sel == Approx (blob::oracle (s, 2)).epsilon (1e-12));
  CHECK (p0.ok);
  CHECK (p0.sel == Approx (blob::oracle (s, 0)).epsilon (1e-12));
  CHECK (g0.ok);
  CHECK (g0.sel == Approx (1999.0 / 2000).epsilon (1e-6));
}

TEST_CASE ("PR8911 control: an untyped NULL (db_make_null) and a typed-NULL VARCHAR failed before as well",
	   "[contract][eq]")
{
  PT_NODE *x = column ("x", blob::make (spec_x (DB_TYPE_INTEGER)));
  DB_VALUE n = nullv (), s = typed_null (DB_TYPE_STRING);
  CHECK_FALSE (eq (x, &n).ok);
  CHECK_FALSE (eq (x, &s).ok);
}

TEST_CASE ("PR8911 control: the sum skips a typed NULL and prices the rest (unchanged)", "[contract][sum]")
{
  const blob::spec s = spec_x (DB_TYPE_INTEGER);
  PT_NODE *x = column ("x", blob::make (s));
  DB_VALUE two = ival (2), hv = typed_null (DB_TYPE_INTEGER);
  DB_VALUE *vals[2] = { &hv, &two };
  double sum = -1.0;
  bool ok = false;
  histogram_get_equal_selectivity_sum (x, vals, 2, &sum, &ok);
  CHECK (ok);
  CHECK (sum == Approx (blob::oracle (s, 2)).epsilon (1e-12));
}
