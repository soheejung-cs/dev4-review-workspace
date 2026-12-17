/*
 * PR#9212 -- src/query/parallel/px_scan/px_scan_checker.cpp, two static judges new in the PR:
 *
 *   parallel_scan::is_ordered_list_source (src)  the list built by src keeps an order (its ORDER BY, a GROUP BY the
 *                                                ORDER BY asked for (XASL_G_ORDER_ASKED), an index-scan order), or it
 *                                                is the list of a block that only forwards such a list; a CTE answers
 *                                                for its non-recursive part, a recursive CTE never. The optimizer asks
 *                                                the same thing through scan_is_ordered_list_source ().
 *   parallel_scan::is_input_order_free (arg)     the block's result does not depend on the order of its input rows:
 *                                                HASHBUILD_PROC, or BUILDVALUE_PROC whose aggregates are all order-free.
 *
 * Mode cs: the checker runs while the client builds the XASL (cubrid/CMakeLists.txt does not build this file into
 * cub_server; cs/ and sa/ do).
 *
 * Finding g4-union-all-not-ordered-source (our review of head f0f8b4cd2, px_scan_checker.cpp:311): two list shapes
 * that keep an order are not seen as ordered --
 *   (1) a UNION ALL (UNION_PROC, option Q_ALL, no ORDER BY of its own) whose operand is an ordered list: the union
 *       appends the right list to the left one, so the left operand's order reaches the derived table's list;
 *   (2) a hierarchical block with ORDER SIBLINGS BY: pt_to_connect_by () moves the sort list from the block to its
 *       CONNECT BY xasl (xasl_generation.c 18922-18926: connect_by_xasl->orderby_list = xasl->orderby_list;
 *       xasl->orderby_list = NULL), so the block's own orderby_list is NULL.
 * The [defect] cases assert the current answer (false) -- PASS = defect present. The main session reproduced the
 * effect on a PR-head CS server (INSERT ... SELECT AUTO_INCREMENT order differs from the sorted order).
 *
 * XASL is built the way xasl_generation.c builds it: nodes zeroed then option = Q_ALL, scan_op_type = S_SELECT,
 * parallelism = -1 (regu_init (xasl_node &), xasl_regu_alloc.cpp); access specs zeroed then
 * ACCESS_METHOD_SEQUENTIAL, num_parallel_threads = -1 (regu_spec_target_init); a derived table is a TARGET_LIST spec
 * whose s.list_node.xasl_node is the block that builds the list. Sort lists only need to be non-NULL here.
 */
#include "catch.hpp"
#include "px_scan_checker.hpp"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_analytic.hpp"
#include "storage_common.h"
#include <cstdlib>
#include <cstring>
#include <initializer_list>

/* new in PR#9212 (xasl.h); base 89c0e7a6e lacks it -- the judges are absent there too, so the value only lets the
 * suite compile and report "absent" */
#ifndef XASL_G_ORDER_ASKED
#define XASL_G_ORDER_ASKED 0x8
#endif

/* ---------------------------------------------------------------- hooks (appendix, same TU) */
int unitseam_px_ordered_list_source (XASL_NODE *xasl);	/* 1 / 0 / -1 absent */
int unitseam_px_input_order_free (XASL_NODE *xasl);	/* 1 / 0 / -1 absent */

/* ---------------------------------------------------------------- XASL builders */
template <typename T>
static T *
zalloc ()
{
  /* regu_alloc () + regu_init (): packing-buffer memory, zeroed, no constructor */
  return static_cast<T *> (calloc (1, sizeof (T)));
}

static XASL_NODE *
xnode (PROC_TYPE type)
{
  XASL_NODE *x = zalloc<XASL_NODE> ();
  x->type = type;
  x->option = Q_ALL;
  x->scan_op_type = S_SELECT;
  x->parallelism = -1;
  return x;
}

static ACCESS_SPEC_TYPE *
spec_of (TARGET_TYPE type)
{
  ACCESS_SPEC_TYPE *s = zalloc<ACCESS_SPEC_TYPE> ();
  s->type = type;
  s->access = ACCESS_METHOD_SEQUENTIAL;
  s->num_parallel_threads = -1;
  return s;
}

static SORT_LIST *
sort_key ()
{
  return zalloc<SORT_LIST> ();
}

/* a block reading a heap table: SELECT ... FROM t [ORDER BY ...] */
static XASL_NODE *
heap_block (bool ordered)
{
  XASL_NODE *x = xnode (BUILDLIST_PROC);
  x->spec_list = spec_of (TARGET_CLASS);
  if (ordered)
    {
      x->orderby_list = sort_key ();
    }
  return x;
}

/* a block that reads the list of src: SELECT ... FROM (src) d */
static XASL_NODE *
list_reader (PROC_TYPE type, XASL_NODE *src)
{
  XASL_NODE *x = xnode (type);
  x->spec_list = spec_of (TARGET_LIST);
  x->spec_list->s.list_node.xasl_node = src;
  return x;
}

static XASL_NODE *
union_of (XASL_NODE *left, XASL_NODE *right, QUERY_OPTIONS option)
{
  XASL_NODE *u = xnode (UNION_PROC);
  u->option = option;
  u->proc.union_.left = left;
  u->proc.union_.right = right;
  return u;
}

static XASL_NODE *
cte_of (XASL_NODE *non_recursive, XASL_NODE *recursive)
{
  XASL_NODE *c = xnode (CTE_PROC);
  c->proc.cte.non_recursive_part = non_recursive;
  c->proc.cte.recursive_part = recursive;
  return c;
}

/* SELECT ... FROM t CONNECT BY ... [ORDER SIBLINGS BY ...]: pt_to_connect_by () hangs a CONNECTBY_PROC on
 * connect_by_ptr and, for ORDER SIBLINGS BY, moves the sort list onto it (xasl_generation.c 18922-18926) */
static XASL_NODE *
hierarchical_block (bool order_siblings)
{
  XASL_NODE *x = heap_block (false);
  x->connect_by_ptr = xnode (CONNECTBY_PROC);
  x->connect_by_ptr->spec_list = spec_of (TARGET_CLASS);
  if (order_siblings)
    {
      x->connect_by_ptr->orderby_list = sort_key ();
    }
  return x;
}

static XASL_NODE *
buildvalue_of (std::initializer_list<FUNC_CODE> functions)
{
  XASL_NODE *x = xnode (BUILDVALUE_PROC);
  x->spec_list = spec_of (TARGET_LIST);
  AGGREGATE_TYPE **tail = &x->proc.buildvalue.agg_list;
  for (FUNC_CODE f : functions)
    {
      AGGREGATE_TYPE *a = zalloc<AGGREGATE_TYPE> ();
      a->function = f;
      *tail = a;
      tail = &a->next;
    }
  return x;
}

static int
ordered (XASL_NODE *x)
{
  return unitseam_px_ordered_list_source (x);
}

static int
order_free (XASL_NODE *x)
{
  return unitseam_px_input_order_free (x);
}

/* ================================================================ is_ordered_list_source () */

TEST_CASE ("C1: a block with an ORDER BY builds an ordered list, one without does not", "[contract]")
{
  REQUIRE (ordered (heap_block (true)) == 1);
  REQUIRE (ordered (heap_block (false)) == 0);
  REQUIRE (ordered (nullptr) == 0);
}

TEST_CASE ("C2: a GROUP BY the ORDER BY asked for (XASL_G_ORDER_ASKED) is ordered, other g_order_free bits are not",
	   "[contract]")
{
  XASL_NODE *g = heap_block (false);
  g->proc.buildlist.groupby_list = sort_key ();
  g->proc.buildlist.g_order_free = XASL_G_ORDER_ASKED;
  REQUIRE (ordered (g) == 1);

  g->proc.buildlist.g_order_free = XASL_G_ORDER_FREE_ORDERBY | XASL_G_ORDER_FREE_SET;
  REQUIRE (ordered (g) == 0);

  /* the bit belongs to buildlist_proc_node: a BUILDVALUE does not read it */
  XASL_NODE *v = buildvalue_of ({PT_SUM});
  v->spec_list = spec_of (TARGET_CLASS);
  REQUIRE (ordered (v) == 0);
}

TEST_CASE ("C3: an index-scan order result (after_iscan_list, no GROUP BY, not DISTINCT) is ordered", "[contract]")
{
  XASL_NODE *x = heap_block (false);
  x->after_iscan_list = sort_key ();
  REQUIRE (ordered (x) == 1);

  x->option = Q_DISTINCT;
  REQUIRE (ordered (x) == 0);
}

TEST_CASE ("C4: a non-recursive CTE answers for its non-recursive part", "[contract]")
{
  REQUIRE (ordered (cte_of (heap_block (true), nullptr)) == 1);
  REQUIRE (ordered (cte_of (heap_block (false), nullptr)) == 0);
  /* a CTE whose part is itself a pass-through over an ordered list */
  REQUIRE (ordered (cte_of (list_reader (BUILDLIST_PROC, heap_block (true)), nullptr)) == 1);
}

TEST_CASE ("C5: a recursive CTE is never an ordered list, whatever its non-recursive part", "[contract]")
{
  REQUIRE (ordered (cte_of (heap_block (true), heap_block (true))) == 0);
  REQUIRE (ordered (cte_of (heap_block (false), heap_block (false))) == 0);
}

TEST_CASE ("C6: a pass-through BUILDLIST (TARGET_LIST spec, no ORDER BY/DISTINCT/GROUP BY/analytic) inherits its "
	   "input's answer, through several levels", "[contract]")
{
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, heap_block (true))) == 1);
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, heap_block (false))) == 0);
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, list_reader (BUILDLIST_PROC, heap_block (true)))) == 1);
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, list_reader (BUILDLIST_PROC, heap_block (false)))) == 0);
  /* a pass-through over a non-recursive CTE over an ordered block */
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, cte_of (heap_block (true), nullptr))) == 1);
  /* ... over a recursive one */
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, cte_of (heap_block (true), heap_block (true)))) == 0);
}

TEST_CASE ("C7: a block over an ordered list that is not a pass-through does not inherit the order", "[contract]")
{
  XASL_NODE *src = heap_block (true);

  XASL_NODE *distinct = list_reader (BUILDLIST_PROC, src);
  distinct->option = Q_DISTINCT;
  REQUIRE (ordered (distinct) == 0);

  XASL_NODE *grouped = list_reader (BUILDLIST_PROC, src);
  grouped->proc.buildlist.groupby_list = sort_key ();
  REQUIRE (ordered (grouped) == 0);

  XASL_NODE *analytic = list_reader (BUILDLIST_PROC, src);
  analytic->proc.buildlist.a_eval_list = zalloc<ANALYTIC_EVAL_TYPE> ();
  REQUIRE (ordered (analytic) == 0);

  /* the spec must be the list: a heap block with no ORDER BY is not ordered */
  REQUIRE (ordered (heap_block (false)) == 0);

  /* BUILDVALUE over an ordered list: a single row, not a pass-through */
  XASL_NODE *agg = buildvalue_of ({PT_SUM});
  agg->spec_list->s.list_node.xasl_node = src;
  REQUIRE (ordered (agg) == 0);
}

TEST_CASE ("C8: UNION DISTINCT and UNION ALL of unordered operands are not ordered (holds before and after a fix)",
	   "[contract]")
{
  REQUIRE (ordered (union_of (heap_block (true), heap_block (true), Q_DISTINCT)) == 0);
  REQUIRE (ordered (union_of (heap_block (false), heap_block (false), Q_ALL)) == 0);
  /* a UNION ALL with its own ORDER BY is ordered (the orderby_list branch) */
  XASL_NODE *u = union_of (heap_block (false), heap_block (false), Q_ALL);
  u->orderby_list = sort_key ();
  REQUIRE (ordered (u) == 1);
}

TEST_CASE ("C9: a hierarchical block without ORDER SIBLINGS BY is not ordered (holds before and after a fix)",
	   "[contract]")
{
  REQUIRE (ordered (hierarchical_block (false)) == 0);
}

TEST_CASE ("PR9212 F-union (1): UNION ALL whose left operand is an ordered list is judged unordered "
	   "(current behaviour, PASS = defect present)", "[defect]")
{
  XASL_NODE *u = union_of (heap_block (true), heap_block (false), Q_ALL);
  REQUIRE (ordered (u) == 0);

  /* both operands ordered, and a pass-through derived table over the union */
  XASL_NODE *both = union_of (heap_block (true), heap_block (true), Q_ALL);
  REQUIRE (ordered (both) == 0);
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, both)) == 0);
}

TEST_CASE ("PR9212 F-union (2): ORDER SIBLINGS BY moved onto connect_by_ptr->orderby_list is judged unordered "
	   "(current behaviour, PASS = defect present)", "[defect]")
{
  XASL_NODE *h = hierarchical_block (true);
  REQUIRE (h->orderby_list == nullptr);
  REQUIRE (h->connect_by_ptr->orderby_list != nullptr);
  REQUIRE (ordered (h) == 0);
  REQUIRE (ordered (list_reader (BUILDLIST_PROC, h)) == 0);
}

/* ================================================================ is_input_order_free () */

TEST_CASE ("O1: HASHBUILD_PROC ignores the order of its input", "[contract]")
{
  XASL_NODE *h = xnode (HASHBUILD_PROC);
  h->spec_list = spec_of (TARGET_LIST);
  REQUIRE (order_free (h) == 1);
}

TEST_CASE ("O2: BUILDVALUE whose aggregates are all order-free (SUM, COUNT, COUNT(*), MIN, MAX, AVG, ...) ignores the "
	   "order", "[contract]")
{
  REQUIRE (order_free (buildvalue_of ({PT_SUM})) == 1);
  REQUIRE (order_free (buildvalue_of ({PT_COUNT})) == 1);
  REQUIRE (order_free (buildvalue_of ({PT_SUM, PT_COUNT})) == 1);
  REQUIRE (order_free (buildvalue_of ({PT_COUNT_STAR, PT_MIN, PT_MAX, PT_AVG, PT_STDDEV, PT_VARIANCE,
				       PT_AGG_BIT_AND, PT_AGG_BIT_OR, PT_AGG_BIT_XOR})) == 1);
}

TEST_CASE ("O3: a single order-dependent aggregate (GROUP_CONCAT) anywhere in the list makes BUILDVALUE order-bound",
	   "[contract]")
{
  REQUIRE (order_free (buildvalue_of ({PT_GROUP_CONCAT})) == 0);
  REQUIRE (order_free (buildvalue_of ({PT_SUM, PT_GROUP_CONCAT})) == 0);
  REQUIRE (order_free (buildvalue_of ({PT_SUM, PT_COUNT, PT_GROUP_CONCAT})) == 0);
  REQUIRE (order_free (buildvalue_of ({PT_GROUP_CONCAT, PT_COUNT})) == 0);
}

TEST_CASE ("O4: BUILDVALUE without aggregates, BUILDLIST (also with GROUP BY) and other procs are order-bound",
	   "[contract]")
{
  REQUIRE (order_free (buildvalue_of ({})) == 0);
  REQUIRE (order_free (list_reader (BUILDLIST_PROC, heap_block (false))) == 0);
  XASL_NODE *g = list_reader (BUILDLIST_PROC, heap_block (false));
  g->proc.buildlist.groupby_list = sort_key ();
  REQUIRE (order_free (g) == 0);
  REQUIRE (order_free (union_of (heap_block (false), heap_block (false), Q_ALL)) == 0);
}
