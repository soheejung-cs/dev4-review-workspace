/*
 * PR#9211 (CBRD-28697) -- qexec_spec_reads_list_once () and qexec_scan_blocks_rewind_root (),
 * src/query/query_executor.c (server).
 *
 * A derived table whose ORDER BY result goes to its parent as it is sorted (S_SORT_STREAM_SCAN) can be read once,
 * from its first row. qexec_spec_reads_list_once () says which parent may take it so; the cases below pin what it
 * lets through and what it keeps on the sorted list file, including the two shapes reviewers found at f99a8c0af
 * (the recursive part of a recursive CTE, and a join whose later scan has more than one scan block), fixed at
 * b6ff99fb0.
 *
 * No fake: both functions only read the XASL. Nodes are calloc'd as regu_alloc + regu_init leave them (parallelism
 * -1, px_executor NULL, sub_xasl_id NULL); the parent is a BUILDLIST whose one spec is a TARGET_LIST over the
 * subquery, which is the first entry of its aptr_list.
 */
#include "catch.hpp"
#include "xasl.h"
#include "query_list.h"
#include <cstdlib>
#include <cstring>

XASL_NODE *unitseam_spec_reads_list_once (XASL_NODE * xasl);
bool unitseam_scan_blocks_rewind_root (XASL_NODE * xasl);

static XASL_NODE *
xnode (PROC_TYPE type, int flag = 0)
{
  XASL_NODE *x = static_cast<XASL_NODE *> (calloc (1, sizeof (XASL_NODE)));
  x->type = type;
  x->flag = flag;
  x->option = Q_ALL;
  x->scan_op_type = S_SELECT;
  x->parallelism = -1;
  return x;
}

static ACCESS_SPEC_TYPE *
spec_over (XASL_NODE * sub)
{
  ACCESS_SPEC_TYPE *s = static_cast<ACCESS_SPEC_TYPE *> (calloc (1, sizeof (ACCESS_SPEC_TYPE)));
  s->type = TARGET_LIST;
  s->s.list_node.xasl_node = sub;
  return s;
}

static ACCESS_SPEC_TYPE *
class_spec (int pruning = 0)
{
  ACCESS_SPEC_TYPE *s = static_cast<ACCESS_SPEC_TYPE *> (calloc (1, sizeof (ACCESS_SPEC_TYPE)));
  s->type = TARGET_CLASS;
  s->pruning_type = pruning;
  return s;
}

/* SELECT ... FROM (SELECT ... ORDER BY ...) d: parent and the uncorrelated derived table */
struct shape
{
  XASL_NODE *parent;
  XASL_NODE *sub;
};

static shape
make (int parent_flag = XASL_ZERO_CORR_LEVEL, int sub_flag = XASL_ZERO_CORR_LEVEL)
{
  shape s;
  s.sub = xnode (BUILDLIST_PROC, sub_flag);
  s.sub->orderby_list = static_cast<SORT_LIST *> (calloc (1, sizeof (SORT_LIST)));
  s.parent = xnode (BUILDLIST_PROC, parent_flag);
  s.parent->spec_list = spec_over (s.sub);
  s.parent->aptr_list = s.sub;
  return s;
}

TEST_CASE ("an uncorrelated parent that reads its ordered derived table once takes the stream", "[contract]")
{
  shape s = make ();
  CHECK (unitseam_spec_reads_list_once (s.parent) == s.parent);

  shape v = make ();
  v.parent->type = BUILDVALUE_PROC;
  CHECK (unitseam_spec_reads_list_once (v.parent) == v.parent);

  shape top = make (XASL_TOP_MOST_XASL, XASL_ZERO_CORR_LEVEL);
  CHECK (unitseam_spec_reads_list_once (top.parent) == top.parent);

  /* a correlated parent over a correlated derived table: both run again together */
  shape c = make (0, 0);
  CHECK (unitseam_spec_reads_list_once (c.parent) == c.parent);
}

TEST_CASE ("a correlated parent over an uncorrelated derived table keeps the list file: it reads the result again",
	   "[contract]")
{
  shape s = make (0, XASL_ZERO_CORR_LEVEL);
  CHECK (unitseam_spec_reads_list_once (s.parent) == NULL);
}

TEST_CASE ("the recursive part of a recursive CTE keeps the list file of its uncorrelated derived table (b6ff99fb0)",
	   "[contract]")
{
  shape s = make ();
  s.parent->cte_recursive_part = true;
  CHECK (unitseam_spec_reads_list_once (s.parent) == NULL);
}

TEST_CASE ("CONNECT BY, a shared view reader, a subquery not in the aptr list or linked to a regu variable, a cached "
	   "or single-tuple subquery, and a subquery without ORDER BY or with GROUP BY keep the list file", "[contract]")
{
  shape a = make (XASL_ZERO_CORR_LEVEL | XASL_HAS_CONNECT_BY);
  CHECK (unitseam_spec_reads_list_once (a.parent) == NULL);

  shape b = make ();
  b.parent->spec_list->flags = (ACCESS_SPEC_FLAG) ACCESS_SPEC_FLAG_SHARED_VIEW_READER;
  CHECK (unitseam_spec_reads_list_once (b.parent) == NULL);

  shape c = make ();
  c.parent->aptr_list = NULL;
  CHECK (unitseam_spec_reads_list_once (c.parent) == NULL);

  shape d = make (XASL_ZERO_CORR_LEVEL, XASL_ZERO_CORR_LEVEL | XASL_LINK_TO_REGU_VARIABLE);
  CHECK (unitseam_spec_reads_list_once (d.parent) == NULL);

  shape e = make ();
  e.sub->is_single_tuple = 1;
  CHECK (unitseam_spec_reads_list_once (e.parent) == NULL);

  shape f = make ();
  f.sub->orderby_list = NULL;
  CHECK (unitseam_spec_reads_list_once (f.parent) == NULL);

  shape g = make ();
  g.sub->proc.buildlist.groupby_list = static_cast<SORT_LIST *> (calloc (1, sizeof (SORT_LIST)));
  CHECK (unitseam_spec_reads_list_once (g.parent) == NULL);

  shape h = make ();
  h.sub->type = UNION_PROC;
  CHECK (unitseam_spec_reads_list_once (h.parent) == NULL);
}

TEST_CASE ("a join whose scan after the main scan has more than one scan block rewinds the main scan: list file "
	   "(b6ff99fb0); a scan driven per outer row stops the walk", "[contract]")
{
  /* ALL sup: the inner scan has two specs */
  shape a = make ();
  XASL_NODE *inner = xnode (SCAN_PROC);
  inner->spec_list = class_spec ();
  inner->spec_list->next = class_spec ();
  a.parent->scan_ptr = inner;
  CHECK (unitseam_scan_blocks_rewind_root (a.parent));
  CHECK (unitseam_spec_reads_list_once (a.parent) == NULL);

  /* a partitioned inner that is not driven per outer row */
  shape b = make ();
  XASL_NODE *pinner = xnode (SCAN_PROC);
  pinner->spec_list = class_spec (DB_PARTITIONED_CLASS);
  b.parent->scan_ptr = pinner;
  CHECK (unitseam_scan_blocks_rewind_root (b.parent));
  CHECK (unitseam_spec_reads_list_once (b.parent) == NULL);

  /* a plain inner: one block */
  shape c = make ();
  XASL_NODE *plain = xnode (SCAN_PROC);
  plain->spec_list = class_spec ();
  c.parent->scan_ptr = plain;
  CHECK_FALSE (unitseam_scan_blocks_rewind_root (c.parent));
  CHECK (unitseam_spec_reads_list_once (c.parent) == c.parent);

  /* the multi-spec scan comes after a scan driven per outer row: that scan walks its own blocks */
  shape d = make ();
  XASL_NODE *semi = xnode (SCAN_PROC, XASL_NL_SEMIJOIN);
  semi->spec_list = class_spec ();
  XASL_NODE *after = xnode (SCAN_PROC);
  after->spec_list = class_spec ();
  after->spec_list->next = class_spec ();
  semi->scan_ptr = after;
  d.parent->scan_ptr = semi;
  CHECK_FALSE (unitseam_scan_blocks_rewind_root (d.parent));

  /* boundary: the multi-spec scan is the second scan, behind a plain one */
  shape e = make ();
  XASL_NODE *p1 = xnode (SCAN_PROC);
  p1->spec_list = class_spec ();
  XASL_NODE *p2 = xnode (SCAN_PROC);
  p2->spec_list = class_spec ();
  p2->spec_list->next = class_spec ();
  p1->scan_ptr = p2;
  e.parent->scan_ptr = p1;
  CHECK (unitseam_scan_blocks_rewind_root (e.parent));
}
