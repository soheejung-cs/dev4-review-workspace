/*
 * PR#9210 (CBRD-28709) -- parallel subquery checker, src/query/parallel/px_query_execute/px_query_checker.cpp.
 * Mode cs: the client runs check_parallel_subquery_possible () while it generates the XASL
 * (xasl_generation.c 24961, 30968); cubrid/CMakeLists.txt does not build this file into cub_server, cs/ and sa/ do.
 *
 * Claim of the PR: a click counter (INCR/DECR -> xasl->selected_upd_list) on a node below the root disables
 * statement-wide parallel subquery execution (add_xasl_recursive: xasl != m_root && selected_upd_list != NULL
 * -> m_is_parallel_executable = false); a click counter on the root keeps it eligible.
 * Observable: check_parallel_subquery_possible () sets XASL_NO_PARALLEL_SUBQUERY on the root when the statement
 * is not eligible (and returns NO_ERROR either way); xasl_checker::is_parallel_executable () is also read
 * directly through hooks.cpp.
 *
 * Contract suite (no finding). Case names say which outcome is the PR's TO-BE: a "TO-BE" case is expected to
 * FAIL at base (base keeps the statement parallel) and PASS at the head.
 *
 * XASL as xasl_generation.c builds it: nodes zeroed then option Q_ALL / scan_op_type S_SELECT / parallelism -1
 * (regu_init (xasl_node &), xasl_regu_alloc.cpp); heap spec ACCESS_METHOD_SEQUENTIAL, TARGET_CLASS; every
 * uncorrelated query node (the statement root included) carries XASL_ZERO_CORR_LEVEL (xasl_generation.c
 * 24408-24410); pt_to_union_proc () sets proc.union_.left/right and pt_set_aptr () puts the two operands on the
 * UNION_PROC's aptr_list (23349-23378); the click counter is a SELUPD_LIST on the arm's own xasl
 * (pt_to_outlist (..., &xasl->selected_upd_list), 20728; pt_add_click_counter_class_oids walks union arms, 10539).
 * At least two aptr jobs are needed for eligibility at all (is_parallel_executable: m_aptr_set.size () < 2 -> false).
 */
#include "catch.hpp"
#include "px_query_checker.hpp"
#include "xasl.h"
#include "storage_common.h"
#include <cstdlib>

bool unitseam_pxq_is_parallel_executable (XASL_NODE *xasl);

template <typename T>
static T *
zalloc ()
{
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
  XASL_SET_FLAG (x, XASL_ZERO_CORR_LEVEL);	/* uncorrelated query (correlation_level 0) */
  return x;
}

static ACCESS_SPEC_TYPE *
heap_spec ()
{
  ACCESS_SPEC_TYPE *s = zalloc<ACCESS_SPEC_TYPE> ();
  s->type = TARGET_CLASS;
  s->access = ACCESS_METHOD_SEQUENTIAL;
  s->num_parallel_threads = -1;
  return s;
}

/* SELECT ... FROM t (one heap scan) */
static XASL_NODE *
scan_block ()
{
  XASL_NODE *x = xnode (BUILDLIST_PROC);
  x->spec_list = heap_spec ();
  return x;
}

/* INCR/DECR on the block */
static XASL_NODE *
with_click_counter (XASL_NODE *x)
{
  SELUPD_LIST *s = zalloc<SELUPD_LIST> ();
  s->class_oid.volid = 0;
  s->class_oid.pageid = 100;
  s->class_oid.slotid = 1;
  s->select_list_size = 1;
  x->selected_upd_list = s;
  return x;
}

static void
chain_aptr (XASL_NODE *head, std::initializer_list<XASL_NODE *> items)
{
  XASL_NODE **tail = &head->aptr_list;
  for (XASL_NODE *a : items)
    {
      *tail = a;
      tail = &a->next;
    }
}

/* root BUILDLIST: SELECT ... FROM t WHERE ... (SELECT ... FROM u) ... (SELECT ... FROM v) */
static XASL_NODE *
root_with_two_uncorrelated_subqueries (bool root_click, bool sub_click)
{
  XASL_NODE *root = scan_block ();
  XASL_NODE *s1 = scan_block ();
  XASL_NODE *s2 = scan_block ();
  if (root_click)
    {
      with_click_counter (root);
    }
  if (sub_click)
    {
      with_click_counter (s2);
    }
  chain_aptr (root, {s1, s2});
  return root;
}

/* SELECT ... FROM t UNION ALL SELECT ... FROM u */
static XASL_NODE *
union_of (XASL_NODE *left, XASL_NODE *right)
{
  XASL_NODE *u = xnode (UNION_PROC);
  u->proc.union_.left = left;
  u->proc.union_.right = right;
  chain_aptr (u, {left, right});
  return u;
}

static bool
flagged_serial (XASL_NODE *root)
{
  REQUIRE (check_parallel_subquery_possible (root) == NO_ERROR);
  return XASL_IS_FLAGED (root, XASL_NO_PARALLEL_SUBQUERY);
}

TEST_CASE ("PR9210 control: root BUILDLIST without click counter, two uncorrelated subqueries -> parallel-eligible",
	   "[contract]")
{
  XASL_NODE *root = root_with_two_uncorrelated_subqueries (false, false);
  CHECK (unitseam_pxq_is_parallel_executable (root));
  XASL_NODE *root2 = root_with_two_uncorrelated_subqueries (false, false);
  CHECK_FALSE (flagged_serial (root2));
}

TEST_CASE ("PR9210 contract (same as base): click counter on the root BUILDLIST keeps two uncorrelated subqueries parallel-eligible",
	   "[contract]")
{
  XASL_NODE *root = root_with_two_uncorrelated_subqueries (true, false);
  CHECK (unitseam_pxq_is_parallel_executable (root));
  XASL_NODE *root2 = root_with_two_uncorrelated_subqueries (true, false);
  CHECK_FALSE (flagged_serial (root2));
}

TEST_CASE ("PR9210 control: root BUILDLIST with a single uncorrelated subquery is serial regardless of click counter (fewer than two jobs)",
	   "[contract]")
{
  XASL_NODE *root = scan_block ();
  with_click_counter (root);
  chain_aptr (root, {scan_block ()});
  CHECK_FALSE (unitseam_pxq_is_parallel_executable (root));
  XASL_NODE *root2 = scan_block ();
  with_click_counter (root2);
  chain_aptr (root2, {scan_block ()});
  CHECK (flagged_serial (root2));
}

TEST_CASE ("PR9210 control: UNION_PROC root, no click counter -> parallel-eligible (same as base)", "[contract]")
{
  XASL_NODE *u = union_of (scan_block (), scan_block ());
  CHECK (unitseam_pxq_is_parallel_executable (u));
  XASL_NODE *u2 = union_of (scan_block (), scan_block ());
  CHECK_FALSE (flagged_serial (u2));
}

TEST_CASE ("PR9210 TO-BE (base differs): UNION_PROC root whose second operand has a click counter -> not parallel, root flagged XASL_NO_PARALLEL_SUBQUERY",
	   "[contract]")
{
  XASL_NODE *u = union_of (scan_block (), with_click_counter (scan_block ()));
  CHECK_FALSE (unitseam_pxq_is_parallel_executable (u));
  XASL_NODE *u2 = union_of (scan_block (), with_click_counter (scan_block ()));
  CHECK (flagged_serial (u2));
  /* the arm itself is not flagged: the decision is statement-wide (root flag), not per block */
  CHECK_FALSE (XASL_IS_FLAGED (u2->proc.union_.right, XASL_NO_PARALLEL_SUBQUERY));
}

TEST_CASE ("PR9210 TO-BE (base differs): UNION_PROC root whose first operand has a click counter -> not parallel",
	   "[contract]")
{
  XASL_NODE *u = union_of (with_click_counter (scan_block ()), scan_block ());
  CHECK_FALSE (unitseam_pxq_is_parallel_executable (u));
  XASL_NODE *u2 = union_of (with_click_counter (scan_block ()), scan_block ());
  CHECK (flagged_serial (u2));
}

TEST_CASE ("PR9210 TO-BE (base differs): click counter in an uncorrelated aptr subquery below a BUILDLIST root -> not parallel",
	   "[contract]")
{
  XASL_NODE *root = root_with_two_uncorrelated_subqueries (false, true);
  CHECK_FALSE (unitseam_pxq_is_parallel_executable (root));
  XASL_NODE *root2 = root_with_two_uncorrelated_subqueries (false, true);
  CHECK (flagged_serial (root2));
}
