/*
 * PR#9189 (CBRD-28712) -- qo_null_eval () of src/optimizer/rewriter/query_rewrite_term.c (CS_MODE), PT_DOT_ arm: a path
 * expression is NULL when the object it starts from is NULL.  The outer join reduction (qo_expr_rejects_null ()) and
 * the empty-subquery fold (qo_null_where_rejects ()) read it.
 *
 *   P1 [contract] pw.r.a, target pw (the head pw.r is a NULL-padded column): UNKNOWN (base e0cedd824: ANY)
 *   P2 [contract] pw.r.q.a, target pw (two steps): UNKNOWN (base: ANY)
 *   P3 [contract] pw.r.a = 3 as a predicate, target pw: UNKNOWN only -- rejects NULL (base: TRUE|FALSE|UNKNOWN)
 *   P4 [contract] boundary: the end name's spec is the target (a path entity spec padded with NULL): UNKNOWN (as base)
 *   P5 [contract] boundary: the head is a column of another spec: ANY (as base)
 *   P6 [contract] boundary: the head is a class attribute of the target spec (not padded by an outer join): ANY (as base)
 *
 * No seam: qo_null_eval* is the real code.  Nodes are built by hand (calloc'd PT_NODE, no parser), the target is a
 * spec id with no name (all PT_NORMAL / PT_OID_ATTR columns of the spec).
 */
#include "catch.hpp"
#include "config.h"
#include "dbtype.h"
#include "parser.h"
#include "parse_tree.h"
#include "string_regex.hpp"
#include <cstdlib>
#include <vector>

namespace cubregex
{
  const char *get_engine_name (const engine_type & type)
  {
    return type == engine_type::LIB_RE2 ? "re2" : "cppstd";
  }
}

int unit_null_eval_dot (PARSER_CONTEXT * parser, PT_NODE * node, UINTPTR spec_id);
extern int unit_null_eval_dot_unknown, unit_null_eval_dot_any;

namespace
{
  const UINTPTR SPEC_PW = 1, SPEC_TD = 2, SPEC_PATH = 3, SPEC_PATH2 = 4;

  struct arena
  {
    std::vector<PT_NODE *> nodes;
    ~arena ()
    {
      for (PT_NODE * n:nodes)
	{
	  free (n);
	}
    }
    PT_NODE *node (PT_NODE_TYPE t)
    {
      PT_NODE *n = (PT_NODE *) calloc (1, sizeof (PT_NODE));
      n->node_type = t;
      nodes.push_back (n);
      return n;
    }
    PT_NODE *name (const char *nm, UINTPTR spec, PT_MISC_TYPE meta = PT_NORMAL, PT_TYPE_ENUM type = PT_TYPE_INTEGER)
    {
      PT_NODE *n = node (PT_NAME);
      n->info.name.original = nm;
      n->info.name.spec_id = spec;
      n->info.name.meta_class = meta;
      n->type_enum = type;
      return n;
    }
    PT_NODE *dot (PT_NODE * a1, PT_NODE * a2)
    {
      PT_NODE *n = node (PT_DOT_);
      n->info.dot.arg1 = a1;
      n->info.dot.arg2 = a2;
      n->type_enum = a2->type_enum;
      return n;
    }
    PT_NODE *ival (int v)
    {
      PT_NODE *n = node (PT_VALUE);
      n->type_enum = PT_TYPE_INTEGER;
      n->info.value.data_value.i = v;
      return n;
    }
    PT_NODE *eq (PT_NODE * a1, PT_NODE * a2)
    {
      PT_NODE *n = node (PT_EXPR);
      n->info.expr.op = PT_EQ;
      n->info.expr.arg1 = a1;
      n->info.expr.arg2 = a2;
      n->type_enum = PT_TYPE_LOGICAL;
      return n;
    }
  };

  /* pw.r.a: r is an object column of pw, a is a column of the path entity spec of r */
  PT_NODE *pw_r_a (arena & a)
  {
    return a.dot (a.name ("r", SPEC_PW, PT_NORMAL, PT_TYPE_OBJECT), a.name ("a", SPEC_PATH));
  }
}

TEST_CASE ("P1 [contract] pw.r.a with pw NULL-padded is NULL (base: ANY)", "[contract]")
{
  arena a;
  CHECK (unit_null_eval_dot (NULL, pw_r_a (a), SPEC_PW) == unit_null_eval_dot_unknown);
}

TEST_CASE ("P2 [contract] pw.r.q.a with pw NULL-padded is NULL (base: ANY)", "[contract]")
{
  arena a;
  PT_NODE *r_q = a.dot (a.name ("r", SPEC_PW, PT_NORMAL, PT_TYPE_OBJECT), a.name ("q", SPEC_PATH, PT_NORMAL,
										    PT_TYPE_OBJECT));
  CHECK (unit_null_eval_dot (NULL, a.dot (r_q, a.name ("a", SPEC_PATH2)), SPEC_PW) == unit_null_eval_dot_unknown);
}

TEST_CASE ("P3 [contract] pw.r.a = 3 rejects a NULL-padded pw row (base: TRUE|FALSE|UNKNOWN)", "[contract]")
{
  arena a;
  CHECK (unit_null_eval_dot (NULL, a.eq (pw_r_a (a), a.ival (3)), SPEC_PW) == unit_null_eval_dot_unknown);
}

TEST_CASE ("P4 [contract] boundary: the end name's spec is the target -- NULL, as on develop", "[contract]")
{
  arena a;
  CHECK (unit_null_eval_dot (NULL, pw_r_a (a), SPEC_PATH) == unit_null_eval_dot_unknown);
}

TEST_CASE ("P5 [contract] boundary: a path from a column of another spec -- no claim", "[contract]")
{
  arena a;
  PT_NODE *td_r_a = a.dot (a.name ("r", SPEC_TD, PT_NORMAL, PT_TYPE_OBJECT), a.name ("a", SPEC_PATH));
  CHECK (unit_null_eval_dot (NULL, td_r_a, SPEC_PW) == unit_null_eval_dot_any);
}

TEST_CASE ("P6 [contract] boundary: a path from a class attribute of the target is not padded -- no claim", "[contract]")
{
  arena a;
  PT_NODE *cls_r_a = a.dot (a.name ("r", SPEC_PW, PT_META_ATTR, PT_TYPE_OBJECT), a.name ("a", SPEC_PATH));
  CHECK (unit_null_eval_dot (NULL, cls_r_a, SPEC_PW) == unit_null_eval_dot_any);
}
