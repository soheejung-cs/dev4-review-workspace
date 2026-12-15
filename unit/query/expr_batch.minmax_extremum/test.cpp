/*
 * PR#9185 (CBRD-28355) -- the batch MIN/MAX of NUMERIC and string operands (src/query/expr_batch.c, server mode),
 * TU-static, reached through the appendix:
 *
 *   eb_num_raise ()     coefficient * 10^d, false (coefficient untouched) where the product no longer fits an int128
 *   eb_num_order ()     the order of two (coefficient, scale) elements -- must be numeric_db_value_compare ()'s
 *                       (numeric_opfunc.c, linked as the real TU), the row path's NUMERIC cmpval, including the branch
 *                       where raising one side overflows (its magnitude then passes any coefficient)
 *   eb_extremum_num ()  a chunk's extreme row: NULLs skipped, -1 when all are NULL, *cnt = the non-NULL count, a strict
 *                       comparison so the first of equal values stays (the row path's cmpval () > 0 / < 0)
 *   eb_extremum_str ()  the same over a string column's cells, compared by the collation's fastcmp with
 *                       ti = ignore_trailing_space || CHAR -- mr_cmpval_string () (ti = the parameter) and
 *                       mr_cmpval_char () (ti unless one side is not CHAR) in object_primitive.c
 *
 *   [contract]  every case.  Oracles: numeric_db_value_compare () on numeric_agg_expr_to_dbv () values, and an
 *               independent exact decimal comparison written below (digit strings aligned on the decimal point); for
 *               strings, the row path's loop over the real built-in collations' fastcmp (language_support.c).
 *   No [defect] case: this is the contract suite of procedure 3-1(c), no finding to reproduce.
 *
 * At the base (before PR#9185) none of the four functions exists: every hook reports "absent" and each case FAILs on
 * REQUIRE (present) -- new code, no base comparison.
 *
 * Faked: nothing on these paths.  Linked real TUs: numeric_opfunc.c, language_support.c, intl_support.c, chartype.c,
 * system_parameter.c (prm_Def defaults: ignore_trailing_space = false -- eb_extremum_str () caches it in a function
 * static at the first call, so only the default is exercised; with the parameter on, VARCHAR would take ti too).
 * The fakes below are only what a booted server process has (as storage/heap_file.share_string).
 */
#include "catch.hpp"

#include "dbtype.h"
#include "numeric_opfunc.h"
#include "language_support.h"
#include "intl_support.h"
#include "system_parameter.h"
#include "boot_sr.h"
#include "error_manager.h"
#include "environment_variable.h"
#include "string_regex.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

/* ---------------------------------------------------------------- fakes: what a booted server process has */

namespace cubthread
{
  std::size_t system_core_count (void)
  {
    return 8;
  }
}
namespace cubregex
{
  const char *get_engine_name (const engine_type & type)
  {
    return type == engine_type::LIB_RE2 ? "re2" : "cppstd";
  }
}

/* DOWN keeps prm_get_value () on the prm_Def defaults (no session copy, no thread entry) */
BOOT_SERVER_STATUS boot_Server_status = BOOT_SERVER_DOWN;

/* environment_variable.c: no CUBRID_* variable is set (lang_init_builtin reads CUBRID_MSG_LANG) */
const char *
envvar_get (const char *)
{
  return NULL;
}

void
envvar_trim_char (char *env_val, const int c)
{
  if (env_val == NULL)
    {
      return;
    }
  size_t size = strlen (env_val);
  if (*env_val == c && size > 2)
    {
      memmove (env_val, env_val + 1, size - 2);
      env_val[size - 2] = '\0';
    }
}

/* string_opfunc.c (not linked): lang_init_builtin () fills the built-in locales' month/day names -- no date here */
void
init_builtin_calendar_names (LANG_LOCALE_DATA *)
{
}

/* ---------------------------------------------------------------- hooks.cpp */

extern bool unitseam_eb_num_raise (__int128 * c, int d, bool *present);
extern int unitseam_eb_num_order (__int128 x, int xs, __int128 y, int ys, bool *present);
extern int unitseam_eb_extremum_num (bool n64, bool scalar, void *data, unsigned char *isnull, short *scales,
				     short scale, const int *sel, int n_sel, bool is_min, int *cnt, bool *present);
extern int unitseam_eb_extremum_str (int type, int collation, int codeset, const char **agg_str, int *agg_len,
				     const int *sel, int n_sel, bool is_min, int *cnt, bool *present);
extern int unitseam_eb_str_eq_kind (int collation, int codeset);

/* ---------------------------------------------------------------- NUMERIC oracles */

typedef __int128 i128;
typedef unsigned __int128 u128;

static i128
pow10_i (int e)
{
  i128 p = 1;
  while (e-- > 0)
    {
      p *= 10;
    }
  return p;
}

static const i128 P38 = pow10_i (38);	/* 10^38: the 38-digit bound */
static const i128 I128_MAX = (i128) (((u128) 1 << 127) - 1);

static std::string
digits_of (u128 m)
{
  std::string s;
  do
    {
      s.push_back ((char) ('0' + (int) (m % 10)));
      m /= 10;
    }
  while (m != 0);
  std::reverse (s.begin (), s.end ());
  return s;
}

/* independent exact order: |c| as a digit string with s places after the point, trailing zeros of the coefficient
 * stripped; then the count of integer digits, then the digits */
static int
ref_exact (i128 x, int xs, i128 y, int ys)
{
  int sx = (x > 0) - (x < 0), sy = (y > 0) - (y < 0);

  if (sx != sy)
    {
      return (sx > sy) ? 1 : -1;
    }
  if (sx == 0)
    {
      return 0;
    }
  auto norm =[](i128 c, int s, std::string & d, long &intdig)
  {
    u128 m = (c < 0) ? (u128) (-c) : (u128) c;
    d = digits_of (m);
    while (d.size () > 1 && d.back () == '0')
      {
	d.pop_back ();
	s--;
      }
    intdig = (long) d.size () - s;	/* the position of the leading digit */
  };
  std::string dx, dy;
  long ix, iy;
  norm (x, xs, dx, ix);
  norm (y, ys, dy, iy);
  int mag;
  if (ix != iy)
    {
      mag = (ix > iy) ? 1 : -1;
    }
  else
    {
      size_t n = std::max (dx.size (), dy.size ());
      dx.resize (n, '0');
      dy.resize (n, '0');
      int c = dx.compare (dy);
      mag = (c > 0) - (c < 0);
    }
  return (sx > 0) ? mag : -mag;
}

/* the row path: numeric_db_value_compare () on the DB_VALUEs eb_pack_dbv () would build (numeric_agg_expr_to_dbv) */
static int
ref_db (i128 x, int xs, i128 y, int ys)
{
  NUMERIC_AGG_EXPR_VAL a, b;
  DB_VALUE va, vb, ans;

  a.coefficient = (x < 0) ? (u128) (-x) : (u128) x;
  a.scale = xs;
  a.is_negative = (x < 0);
  b.coefficient = (y < 0) ? (u128) (-y) : (u128) y;
  b.scale = ys;
  b.is_negative = (y < 0);
  numeric_agg_expr_to_dbv (&a, &va);
  numeric_agg_expr_to_dbv (&b, &vb);
  REQUIRE (numeric_db_value_compare (&va, &vb, &ans) == NO_ERROR);
  int r = db_get_int (&ans);
  return (r > 0) - (r < 0);
}

static std::string
show (i128 c, int s)
{
  return std::string (c < 0 ? "-" : "") + digits_of ((c < 0) ? (u128) (-c) : (u128) c) + "e-" + std::to_string (s);
}

static int
order (i128 x, int xs, i128 y, int ys)
{
  bool present = false;
  int o = unitseam_eb_num_order (x, xs, y, ys, &present);
  REQUIRE (present);
  return o;
}

/* ---------------------------------------------------------------- [contract] eb_num_raise / eb_num_order */

TEST_CASE ("C1: eb_num_raise multiplies by 10^d, refuses (untouched) past int128, zero always fits", "[contract]")
{
  bool present = false;
  i128 c = 15;
  bool ok = unitseam_eb_num_raise (&c, 3, &present);
  REQUIRE (present);
  REQUIRE (ok);
  CHECK (c == 15000);

  c = -7;
  CHECK (unitseam_eb_num_raise (&c, 37, &present));
  CHECK (c == -7 * pow10_i (37));
}

TEST_CASE ("C1b: eb_num_raise boundaries -- 1*10^38 fits, 2*10^38 does not, d > 38 never fits a nonzero", "[contract]")
{
  bool present = false;
  i128 c;

  c = 1;
  bool ok = unitseam_eb_num_raise (&c, 38, &present);
  REQUIRE (present);
  CHECK (ok);
  CHECK (c == P38);
  c = 2;			/* 2e38 > 2^127 - 1 ~ 1.70e38 */
  CHECK_FALSE (unitseam_eb_num_raise (&c, 38, &present));
  CHECK (c == 2);
  c = -1;
  CHECK (unitseam_eb_num_raise (&c, 38, &present));
  CHECK (c == -P38);
  c = 1;
  CHECK_FALSE (unitseam_eb_num_raise (&c, 39, &present));
  CHECK (c == 1);
  c = 0;
  CHECK (unitseam_eb_num_raise (&c, 300, &present));
  CHECK (c == 0);
  c = P38 - 1;			/* 38 nines */
  CHECK_FALSE (unitseam_eb_num_raise (&c, 1, &present));
  CHECK (c == P38 - 1);
  c = 17;			/* 1.7e38 fits under 2^127 - 1 = 170141183460469231731687303715884105727 */
  CHECK (unitseam_eb_num_raise (&c, 37, &present));
  c = 18;
  CHECK_FALSE (unitseam_eb_num_raise (&c, 37, &present));
}

TEST_CASE ("C2: eb_num_order hand cases = numeric_db_value_compare = exact (scales, signs, overflow branch, zero)",
	   "[contract]")
{
  struct
  {
    i128 x;
    int xs;
    i128 y;
    int ys;
    int want;
  } t[] =
  {
    {15, 1, 150, 2, 0},		/* 1.5 = 1.50 */
    {15, 1, 15000, 4, 0},	/* 1.5 = 1.5000 */
    {15000, 4, 15, 1, 0},
    {15, 1, 151, 2, -1},	/* 1.5 < 1.51 */
    {-25, 1, -250, 2, 0},	/* -2.5 = -2.50 */
    {-25, 1, -3, 0, 1},		/* -2.5 > -3 */
    {-3, 0, -2500, 3, -1},
    {0, 0, 0, 7, 0},		/* zero at any scale */
    {0, 5, -1, 30, 1},
    {0, 30, 1, 2, -1},
    {P38 - 1, 0, 1, 2, 1},	/* raising 38 nines overflows: larger magnitude */
    {1, 2, P38 - 1, 0, -1},
    {-(P38 - 1), 0, -1, 39, -1},	/* d = 39 > 38: never fits */
    {-1, 39, -(P38 - 1), 0, 1},
    {P38 - 1, 0, P38 - 1, 1, 1},	/* 99..9 > 9.9..9 */
    {2, 0, P38 * 1 + 0, 38, 1},	/* 2 > 1 (10^38 at scale 38), raise 2 by 38 overflows */
    {1, 0, P38, 38, 0},		/* 1 = 1.000...0 (raise 1 by 38 fits exactly) */
    {-1, 0, -P38, 38, 0},
    {17, 0, I128_MAX, 37, -1},	/* 17 < 17.014...: raise by 37 fits */
    {18, 0, I128_MAX, 37, 1},	/* 18 raised by 37 overflows: larger */
    {-18, 0, -I128_MAX, 37, -1},
    {5, -2, 500, 0, 0},		/* NUMERIC (p, -s): 5e2 = 500 */
    {5, -2, 499, 0, 1},
    {1, -214, 1, 252, 1},	/* the scale range's ends: d = 466 */
    {-1, -214, 1, 252, -1},
    {1, 252, -1, -214, 1},
  };
  for (auto & c:t)
    {
      INFO (show (c.x, c.xs) << " vs " << show (c.y, c.ys));
      CHECK (ref_exact (c.x, c.xs, c.y, c.ys) == c.want);
      CHECK (ref_db (c.x, c.xs, c.y, c.ys) == c.want);
      CHECK (order (c.x, c.xs, c.y, c.ys) == c.want);
      CHECK (order (c.y, c.ys, c.x, c.xs) == -c.want);
    }
}

/* a random coefficient of up to `digits` digits (or anything under 2^127 when digits is 0), sign random */
static i128
rand_coef (std::mt19937_64 & g, int max_digits)
{
  i128 c;
  if (max_digits <= 0)
    {
      c = (i128) ((((u128) g () << 64) | g ()) & (((u128) 1 << 127) - 1));
    }
  else
    {
      int d = (int) (g () % (unsigned) (max_digits + 1));
      c = (d == 0) ? 0 : (i128) ((((u128) g () << 64) | g ()) % (u128) pow10_i (d));
    }
  return (g () & 1) ? -c : c;
}

static int
rand_scale (std::mt19937_64 & g)
{
  switch (g () % 8)
    {
    case 0:
      return -(int) (g () % 6);	/* (p, -s) */
    case 1:
      return (int) (g () % 253);	/* up to DB_MAX_NUMERIC_SCALE */
    case 2:
      return 38 + (int) (g () % 4);
    default:
      return (int) (g () % 12);
    }
}

TEST_CASE ("C3: eb_num_order = numeric_db_value_compare = exact over 300 000 random pairs (equal values seeded)",
	   "[contract]")
{
  std::mt19937_64 g (9185);
  int mismatches = 0, equal_seen = 0, overflow_seen = 0;

  for (int i = 0; i < 300000 && mismatches < 10; i++)
    {
      int md = (g () % 10 == 0) ? 0 : (int) (g () % 39);
      i128 x = rand_coef (g, md), y;
      int xs = rand_scale (g), ys;

      switch (g () % 4)
	{
	case 0:		/* the same value at a larger scale, while it fits */
	  {
	    int k = (int) (g () % 40);
	    i128 z;
	    if (k <= 38 && !__builtin_mul_overflow (x, pow10_i (k), &z) && xs + k <= 252)
	      {
		y = z;
		ys = xs + k;
		break;
	      }
	  }
	  /* fall through */
	case 1:		/* a neighbour */
	  y = x + (i128) ((int) (g () % 3) - 1);
	  ys = xs;
	  if (g () & 1)
	    {
	      ys = rand_scale (g);
	    }
	  break;
	default:
	  y = rand_coef (g, (g () % 10 == 0) ? 0 : (int) (g () % 39));
	  ys = rand_scale (g);
	  break;
	}
      if (y == -I128_MAX - 1 || y > I128_MAX)
	{
	  continue;
	}
      int e = ref_exact (x, xs, y, ys), d = ref_db (x, xs, y, ys), o = order (x, xs, y, ys);
      equal_seen += (e == 0 && xs != ys);
      if (xs != ys)
	{
	  i128 t = (xs < ys) ? x : y;
	  int k = std::abs (ys - xs);
	  i128 z;
	  overflow_seen += (t != 0 && (k > 38 || __builtin_mul_overflow (t, pow10_i (k), &z)));
	}
      if (e != d || e != o)
	{
	  mismatches++;
	  UNSCOPED_INFO (show (x, xs) << " vs " << show (y, ys) << ": exact " << e << " db " << d << " eb " << o);
	}
    }
  CHECK (mismatches == 0);
  CHECK (equal_seen > 1000);
  CHECK (overflow_seen > 1000);
}

/* ---------------------------------------------------------------- [contract] eb_extremum_num */

struct num_chunk
{
  std::vector < i128 > c;	/* EB_NUM data */
  std::vector < int64_t > c64;	/* EB_N64 data */
  std::vector < short >s;
  std::vector < unsigned char >null;
  std::vector < int >sel;
};

/* the row path: walk the selected rows in order, keep the first, replace on a strict comparison */
static int
ref_extremum (const num_chunk & k, bool per_elem, short one_scale, bool is_min, int *cnt)
{
  int best = -1, n = 0;
  for (int r:k.sel)
    {
      if (k.null[r])
	{
	  continue;
	}
      n++;
      if (best < 0)
	{
	  best = r;
	  continue;
	}
      int o = ref_db (k.c[r], per_elem ? k.s[r] : one_scale, k.c[best], per_elem ? k.s[best] : one_scale);
      if (is_min ? (o < 0) : (o > 0))
	{
	  best = r;
	}
    }
  *cnt = n;
  return best;
}

static int
run_num (num_chunk & k, bool n64, bool per_elem, short one_scale, bool is_min, int *cnt)
{
  bool present = false;
  void *data = n64 ? (void *) k.c64.data () : (void *) k.c.data ();
  int r = unitseam_eb_extremum_num (n64, false, data, k.null.data (), per_elem ? k.s.data () : NULL, one_scale,
				    k.sel.data (), (int) k.sel.size (), is_min, cnt, &present);
  REQUIRE (present);
  return r;
}

static num_chunk
chunk_of (std::vector < std::pair < i128, short >>v, std::vector < int >nulls = {}, std::vector < int >sel = {})
{
  num_chunk k;
  for (auto & e:v)
    {
      k.c.push_back (e.first);
      k.c64.push_back ((int64_t) e.first);
      k.s.push_back (e.second);
      k.null.push_back (0);
    }
  for (int r:nulls)
    {
      k.null[r] = 1;
    }
  if (sel.empty ())
    {
      for (int r = 0; r < (int) v.size (); r++)
	{
	  k.sel.push_back (r);
	}
    }
  else
    {
      k.sel = sel;
    }
  return k;
}

TEST_CASE ("C4: eb_extremum_num -- 1.5 / 1.50 / 1.5000 equal: the first row stays for MIN and MAX", "[contract]")
{
  int cnt = -1;
  num_chunk k = chunk_of ({{15, 1}, {150, 2}, {15000, 4}});

  for (bool n64:{false, true})
    {
      CHECK (run_num (k, n64, true, 0, true, &cnt) == 0);
      CHECK (cnt == 3);
      CHECK (run_num (k, n64, true, 0, false, &cnt) == 0);
      CHECK (cnt == 3);
    }
  /* a larger value after the equal ones replaces them; the first of the equal ones is the minimum */
  k = chunk_of ({{150, 2}, {15, 1}, {16, 1}, {15000, 4}});
  CHECK (run_num (k, false, true, 0, true, &cnt) == 0);
  CHECK (run_num (k, false, true, 0, false, &cnt) == 2);
}

TEST_CASE ("C5: eb_extremum_num -- negatives across scales, NULLs skipped, filtered rows ignored", "[contract]")
{
  int cnt = -1;
  /* rows: -2.5, NULL, -2.50, -3, (filtered) -9, -2.4999 */
  num_chunk k = chunk_of ({{-25, 1}, {-99, 0}, {-250, 2}, {-3, 0}, {-9, 0}, {-24999, 4}}, {1}, {0, 1, 2, 3, 5});

  CHECK (run_num (k, false, true, 0, true, &cnt) == 3);	/* -3 */
  CHECK (cnt == 4);
  CHECK (run_num (k, false, true, 0, false, &cnt) == 5);	/* -2.4999 */
  CHECK (cnt == 4);
  k.c[5] = -250000;		/* -2.50000: equal to the first: row 0 stays */
  k.s[5] = 5;
  CHECK (run_num (k, false, true, 0, false, &cnt) == 0);
}

TEST_CASE ("C6: eb_extremum_num -- 38 nines vs smaller values at larger scales (the raise overflows)", "[contract]")
{
  int cnt = -1;
  num_chunk k = chunk_of ({{1, 2}, {P38 - 1, 0}, {-(P38 - 1), 0}, {-1, 39}, {P38 - 1, 1}});

  CHECK (run_num (k, false, true, 0, false, &cnt) == 1);	/* 99..9 */
  CHECK (run_num (k, false, true, 0, true, &cnt) == 2);	/* -99..9 */
  CHECK (cnt == 5);
  /* 2 against 1.000..0 (10^38 at scale 38): raising 2 by 38 overflows, so 2 is larger although its coefficient is not */
  k = chunk_of ({{P38, 38}, {2, 0}, {-P38, 38}, {-2, 0}});
  CHECK (run_num (k, false, true, 0, false, &cnt) == 1);
  CHECK (run_num (k, false, true, 0, true, &cnt) == 3);
}

TEST_CASE ("C7: eb_extremum_num -- zero coefficients at any scale are equal; first kept", "[contract]")
{
  int cnt = -1;
  num_chunk k = chunk_of ({{0, 5}, {0, 0}, {0, 38}, {-1, 40}, {1, 40}});

  CHECK (run_num (k, false, true, 0, true, &cnt) == 3);
  CHECK (run_num (k, false, true, 0, false, &cnt) == 4);
  k = chunk_of ({{0, 5}, {0, 0}, {0, 38}});
  CHECK (run_num (k, false, true, 0, true, &cnt) == 0);
  CHECK (run_num (k, false, true, 0, false, &cnt) == 0);
}

TEST_CASE ("C8: eb_extremum_num -- all NULL (and empty selection): -1, count 0", "[contract]")
{
  int cnt = -1;
  num_chunk k = chunk_of ({{1, 0}, {2, 0}, {3, 0}}, {0, 1, 2});

  for (bool per_elem:{false, true})
    for (bool n64:{false, true})
      {
	cnt = -1;
	CHECK (run_num (k, n64, per_elem, 2, true, &cnt) == -1);
	CHECK (cnt == 0);
	cnt = -1;
	CHECK (run_num (k, n64, per_elem, 2, false, &cnt) == -1);
	CHECK (cnt == 0);
      }
  k.sel.clear ();
  k.sel.reserve (1);
  bool present = false;
  CHECK (unitseam_eb_extremum_num (false, false, k.c.data (), k.null.data (), NULL, 0, k.sel.data (), 0, true, &cnt,
				   &present) == -1);
  CHECK (cnt == 0);
}

TEST_CASE ("C9: eb_extremum_num -- one scale for all (scales NULL): the coefficients order, ties keep the first",
	   "[contract]")
{
  int cnt = -1;
  num_chunk k = chunk_of ({{5, 0}, {-(P38 - 1), 0}, {7, 0}, {P38 - 1, 0}, {P38 - 1, 0}, {-(P38 - 1), 0}});

  CHECK (run_num (k, false, false, 3, true, &cnt) == 1);
  CHECK (run_num (k, false, false, 3, false, &cnt) == 3);
  CHECK (cnt == 6);
}

TEST_CASE ("C10: eb_extremum_num = row path over 20 000 random chunks (EB_NUM/EB_N64, per-element/one scale)",
	   "[contract]")
{
  std::mt19937_64 g (28355);
  int bad = 0;

  for (int it = 0; it < 20000 && bad < 10; it++)
    {
      bool n64 = (g () % 3 == 0), per_elem = (g () % 4 != 0), is_min = g () & 1;
      int n = 1 + (int) (g () % 48);
      short one = (short) (g () % 10);
      num_chunk k;
      /* a small pool so equal values (at different scales) recur */
      std::vector < std::pair < i128, short >>pool;
      for (int p = 0; p < 6; p++)
	{
	  i128 c = rand_coef (g, n64 ? 18 : ((g () % 5 == 0) ? 0 : 38));
	  short s = (short) (per_elem ? rand_scale (g) : one);
	  pool.push_back ({c, s});
	}
      for (int r = 0; r < n; r++)
	{
	  auto e = pool[g () % pool.size ()];
	  if (per_elem && (g () & 1))
	    {
	      /* the same value at a larger scale when it fits the element type */
	      int kk = (int) (g () % 5);
	      i128 z;
	      if (!__builtin_mul_overflow (e.first, pow10_i (kk), &z) && (!n64 || (z < pow10_i (18) && z > -pow10_i (18)))
		  && e.second + kk <= 252)
		{
		  e = {z, (short) (e.second + kk)};
		}
	    }
	  k.c.push_back (e.first);
	  k.c64.push_back ((int64_t) e.first);
	  k.s.push_back (e.second);
	  k.null.push_back (g () % 6 == 0);
	  if (g () % 4 != 0)
	    {
	      k.sel.push_back (r);
	    }
	}
      if (k.sel.empty ())
	{
	  k.sel.reserve (1);
	}
      int rc, ec, want = ref_extremum (k, per_elem, one, is_min, &rc);
      int got = run_num (k, n64, per_elem, one, is_min, &ec);
      if (got != want || rc != ec)
	{
	  bad++;
	  UNSCOPED_INFO ("chunk " << it << ": want row " << want << " cnt " << rc << ", got " << got << " cnt " << ec);
	}
    }
  CHECK (bad == 0);
}

/* ---------------------------------------------------------------- [contract] eb_extremum_str */

static void
boot_lang ()
{
  static bool done = false;
  if (!done)
    {
      done = true;
      lang_init_builtin ();
    }
}

struct str_chunk
{
  std::vector < std::string > v;
  std::vector < char >null;
  std::vector < int >sel;
  std::vector < const char *>p;
  std::vector < int >len;
  void finish ()
  {
    p.clear ();
    len.clear ();
    for (size_t r = 0; r < v.size (); r++)
      {
	p.push_back (null[r] ? NULL : v[r].data ());
	len.push_back ((int) v[r].size ());
      }
    if (sel.empty ())
      {
	sel.reserve (1);
      }
  }
};

/* the row path's MIN/MAX over string values: mr_cmpval_string () (VARCHAR, ti = parameter) or mr_cmpval_char ()
 * (two CHARs, ti always) -- QSTR_COMPARE () = the collation's fastcmp */
static int
ref_extremum_str (const str_chunk & k, int type, int coll, bool is_min, int *cnt)
{
  const bool param = prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE);
  const bool ti = param || type == DB_TYPE_CHAR;
  const LANG_COLLATION *lc = lang_get_collation (coll);
  int best = -1, n = 0;
  for (int r:k.sel)
    {
      if (k.null[r])
	{
	  continue;
	}
      n++;
      if (best < 0)
	{
	  best = r;
	  continue;
	}
      int o = lc->fastcmp (lc, (const unsigned char *) k.v[r].data (), (int) k.v[r].size (),
			   (const unsigned char *) k.v[best].data (), (int) k.v[best].size (), ti);
      if (is_min ? (o < 0) : (o > 0))
	{
	  best = r;
	}
    }
  *cnt = n;
  return best;
}

static int
run_str (str_chunk & k, int type, int coll, int codeset, bool is_min, int *cnt)
{
  bool present = false;
  k.finish ();
  int r = unitseam_eb_extremum_str (type, coll, codeset, k.p.data (), k.len.data (), k.sel.data (), (int) k.sel.size (),
				    is_min, cnt, &present);
  REQUIRE (present);
  return r;
}

static str_chunk
schunk (std::vector < std::string > v, std::vector < int >nulls = {}, std::vector < int >sel = {})
{
  str_chunk k;
  k.v = v;
  k.null.assign (v.size (), 0);
  for (int r:nulls)
    {
      k.null[r] = 1;
    }
  if (sel.empty ())
    {
      for (int r = 0; r < (int) v.size (); r++)
	{
	  k.sel.push_back (r);
	}
    }
  else
    {
      k.sel = sel;
    }
  return k;
}

TEST_CASE ("C11: eb_extremum_str -- VARCHAR keeps trailing spaces significant (parameter off), CHAR ignores them",
	   "[contract]")
{
  boot_lang ();
  REQUIRE_FALSE (prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE));
  int cnt = -1;

  /* utf8_bin, utf8: the gate admits it (eb_str_eq_kind != EB_STR_EQ_COLL) */
  REQUIRE (unitseam_eb_str_eq_kind (LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8) != 0);
  str_chunk k = schunk ({"ab", "ab ", "ab  "});
  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, false, &cnt) == 2);
  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, true, &cnt) == 0);
  CHECK (cnt == 3);
  CHECK (run_str (k, DB_TYPE_CHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, false, &cnt) == 0);
  CHECK (run_str (k, DB_TYPE_CHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, true, &cnt) == 0);
  k = schunk ({"ab  ", "ab", "ab "});
  CHECK (run_str (k, DB_TYPE_CHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, false, &cnt) == 0);
  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, true, &cnt) == 1);
}

TEST_CASE ("C12: eb_extremum_str -- order, NULLs and filtered rows skipped, all NULL gives -1 and count 0",
	   "[contract]")
{
  boot_lang ();
  int cnt = -1;
  str_chunk k = schunk ({"b", "zz", "a", "c", "", "a"}, {1}, {0, 1, 2, 3, 5});

  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_ISO_BINARY, INTL_CODESET_ISO88591, true, &cnt) == 2);
  CHECK (cnt == 4);
  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_ISO_BINARY, INTL_CODESET_ISO88591, false, &cnt) == 3);
  k.sel = {0, 1, 2, 3, 4, 5};	/* the empty string is the minimum */
  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_ISO_BINARY, INTL_CODESET_ISO88591, true, &cnt) == 4);
  k = schunk ({"x", "y"}, {0, 1});
  cnt = -1;
  CHECK (run_str (k, DB_TYPE_VARCHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, true, &cnt) == -1);
  CHECK (cnt == 0);
  k.sel.clear ();
  cnt = -1;
  CHECK (run_str (k, DB_TYPE_CHAR, LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8, false, &cnt) == -1);
  CHECK (cnt == 0);
}

TEST_CASE ("C13: eb_extremum_str = row path over 20 000 random chunks on every admitted built-in collation",
	   "[contract]")
{
  boot_lang ();
  struct
  {
    int coll, codeset;
  } colls[] =
  {
    {LANG_COLL_ISO_BINARY, INTL_CODESET_ISO88591}, {LANG_COLL_UTF8_BINARY, INTL_CODESET_UTF8},
    {LANG_COLL_ISO_EN_CS, INTL_CODESET_ISO88591}, {LANG_COLL_ISO_EN_CI, INTL_CODESET_ISO88591},
    {LANG_COLL_UTF8_EN_CS, INTL_CODESET_UTF8}, {LANG_COLL_UTF8_EN_CI, INTL_CODESET_UTF8},
    {LANG_COLL_UTF8_TR_CS, INTL_CODESET_UTF8}, {LANG_COLL_UTF8_KO_CS, INTL_CODESET_UTF8},
    {LANG_COLL_EUCKR_BINARY, INTL_CODESET_KSC5601_EUC}, {LANG_COLL_BINARY, INTL_CODESET_BINARY},
  };
  std::vector < std::pair < int, int >>admitted;
  std::string names;
  for (auto & c:colls)
    {
      if (unitseam_eb_str_eq_kind (c.coll, c.codeset) != 0)
	{
	  admitted.push_back ({c.coll, c.codeset});
	  names += std::string (lang_get_collation (c.coll)->coll.coll_name) + " ";
	}
    }
  INFO ("admitted: " << names);
  REQUIRE (admitted.size () >= 2);

  std::mt19937_64 g (1234);
  const char alpha[] = { 'a', 'b', 'A', 'B', ' ', '\0', 'z' };
  int bad = 0;
  for (int it = 0; it < 20000 && bad < 10; it++)
    {
      auto c = admitted[g () % admitted.size ()];
      int type = (g () & 1) ? DB_TYPE_CHAR : DB_TYPE_VARCHAR;
      bool is_min = g () & 1;
      int n = 1 + (int) (g () % 24);
      str_chunk k;
      for (int r = 0; r < n; r++)
	{
	  std::string s;
	  int l = (int) (g () % 5);
	  for (int i = 0; i < l; i++)
	    {
	      s.push_back (alpha[g () % sizeof (alpha)]);
	    }
	  k.v.push_back (s);
	  k.null.push_back (g () % 6 == 0);
	  if (g () % 4 != 0)
	    {
	      k.sel.push_back (r);
	    }
	}
      int rc, ec, want = ref_extremum_str (k, type, c.first, is_min, &rc);
      int got = run_str (k, type, c.first, c.second, is_min, &ec);
      if (got != want || rc != ec)
	{
	  bad++;
	  UNSCOPED_INFO ("chunk " << it << " coll " << c.first << " type " << type << ": want " << want << "/" << rc
			 << " got " << got << "/" << ec);
	}
    }
  CHECK (bad == 0);
}
