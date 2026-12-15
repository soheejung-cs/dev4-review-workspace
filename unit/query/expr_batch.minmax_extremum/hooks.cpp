/* unitseam appendix for src/query/expr_batch.c (PR#9185, CBRD-28355): the batch MIN/MAX kernels are TU-static
 *
 *   eb_num_raise ()     a NUMERIC coefficient times 10^d, false where it no longer fits an int128
 *   eb_num_order ()     the order of two (coefficient, scale) NUMERIC elements
 *   eb_extremum_num ()  a chunk's extreme row of a NUMERIC vector (EB_NUM / EB_N64, per-element or one scale)
 *   eb_extremum_str ()  a chunk's extreme row of a CHAR/VARCHAR column whose cells eb_load_agg_strs () read
 *
 * The suite also runs at the base (before PR#9185), where none of these exists and EB_COL has no agg_str/agg_len.
 * Every reference is written ::name inside a template: qualified lookup consults the using-directive for
 * unitseam_absent only when the global namespace declares no such name, so the real function is called where it
 * exists and the fallback (returning absent_t) where it does not -- the hook reports "absent" instead of failing to
 * compile (same device as optimizer/histogram_cl.char_keys, compat/db_vdb.kept_tree_registry).  EB_COL's new members
 * are reached only in the branch kept when eb_extremum_str exists (the column type is a template parameter, so the
 * discarded branch is never instantiated). */
#include <type_traits>
#include <utility>

namespace unitseam_absent
{
  struct absent_t
  {
  };
  template <typename... A> absent_t eb_num_raise (A &&...);
  template <typename... A> absent_t eb_num_order (A &&...);
  template <typename... A> absent_t eb_extremum_num (A &&...);
  template <typename... A> absent_t eb_extremum_str (A &&...);
}
using namespace unitseam_absent;

template <typename I>
static bool
unitseam_num_raise_t (I * c, int d, bool *present)
{
  using R = decltype (::eb_num_raise (c, d));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      *present = false;
      return false;
    }
  else
    {
      *present = true;
      return ::eb_num_raise (c, d);
    }
}

bool
unitseam_eb_num_raise (__int128 * c, int d, bool *present)
{
  return unitseam_num_raise_t<__int128> (c, d, present);
}

template <typename I>
static int
unitseam_num_order_t (I x, int xs, I y, int ys, bool *present)
{
  using R = decltype (::eb_num_order (x, xs, y, ys));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      *present = false;
      return 0;
    }
  else
    {
      *present = true;
      return ::eb_num_order (x, xs, y, ys);
    }
}

int
unitseam_eb_num_order (__int128 x, int xs, __int128 y, int ys, bool *present)
{
  return unitseam_num_order_t<__int128> (x, xs, y, ys, present);
}

/* a NUMERIC vector: n64 picks EB_N64 (int64 data) over EB_NUM (int128 data); scales NULL = one scale for all
 * (vec->scale), else per element (a step result); scalar = EB_VK_SCALAR (one element at index 0 for every row) */
template <typename V>
static int
unitseam_extremum_num_t (V * v, const int *sel, int n_sel, bool is_min, int *cnt, bool *present)
{
  EXPR_BATCH batch;

  memset (&batch, 0, sizeof (batch));
  batch.sel = (int *) sel;
  batch.n_sel = n_sel;
  using R = decltype (::eb_extremum_num (v, &batch, is_min, cnt));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      *present = false;
      *cnt = 0;
      return -1;
    }
  else
    {
      *present = true;
      return ::eb_extremum_num (v, &batch, is_min, cnt);
    }
}

int
unitseam_eb_extremum_num (bool n64, bool scalar, void *data, unsigned char *isnull, short *scales, short scale,
			  const int *sel, int n_sel, bool is_min, int *cnt, bool *present)
{
  EB_VEC v;

  memset (&v, 0, sizeof (v));
  v.data = data;
  v.isnull = isnull;
  v.scales = scales;
  v.scale = scale;
  v.kind = scalar ? EB_VK_SCALAR : EB_VK_SLOT;
  v.etype = n64 ? EB_N64 : EB_NUM;
  v.dbtype = DB_TYPE_NUMERIC;
  return unitseam_extremum_num_t<const EB_VEC> (&v, sel, n_sel, is_min, cnt, present);
}

template <typename C>
static int
unitseam_extremum_str_t (C * col, const char **agg_str, int *agg_len, const int *sel, int n_sel, bool is_min, int *cnt,
			 bool *present)
{
  EXPR_BATCH batch;

  memset (&batch, 0, sizeof (batch));
  batch.sel = (int *) sel;
  batch.n_sel = n_sel;
  using R = decltype (::eb_extremum_str ((const C *) col, &batch, is_min, cnt));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      *present = false;
      *cnt = 0;
      return -1;
    }
  else
    {
      *present = true;
      col->agg_read = 1;
      col->agg_str = agg_str;
      col->agg_len = agg_len;
      return ::eb_extremum_str ((const C *) col, &batch, is_min, cnt);
    }
}

/* type: DB_TYPE_CHAR or DB_TYPE_VARCHAR; agg_str[r] NULL = a NULL cell */
int
unitseam_eb_extremum_str (int type, int collation, int codeset, const char **agg_str, int *agg_len, const int *sel,
			  int n_sel, bool is_min, int *cnt, bool *present)
{
  EB_COL col;

  memset (&col, 0, sizeof (col));
  col.type = (unsigned char) type;
  col.collation = collation;
  col.codeset = codeset;
  return unitseam_extremum_str_t<EB_COL> (&col, agg_str, agg_len, sel, n_sel, is_min, cnt, present);
}

/* the gate eb_minmax_operand_ok () applies to a string operand: not EB_STR_EQ_COLL (0) */
int
unitseam_eb_str_eq_kind (int collation, int codeset)
{
  EB_COL col;

  memset (&col, 0, sizeof (col));
  col.collation = collation;
  col.codeset = codeset;
  return eb_str_eq_kind (&col);
}
