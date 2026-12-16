/*
 * PR#9294 (CBRD-29079) -- expr_regu_has_side_effect () (src/query/expr_compile.c) answers for the whole tree.
 * A program that computes SOME of a list's columns evaluates them before the consumer fetches the rest
 * (expr_prog_compile_roots_impl (): side_effect_covered / side_effect_uncovered; expr_agg_roots ()); a side-effect
 * node on both sides of that line reorders its draws. The PR replaced the compile-time flag bctx->side_effect (set
 * only for arithmetic nodes the compiler reached) by this tree question, and the function now asks
 * expr_regu_runs (regu, { EXPR_RUNS_SIDE_EFFECT, NULL }) instead of walking arith left/right/third only.
 *
 *   (a) T_NEXT_VALUE as the left operand of arithmetic                       head true, base true
 *   (b1) T_NEXT_VALUE in a T_CASE result branch (arith->leftptr / rightptr)  head true, base true (both walk left/right)
 *   (b2) T_NEXT_VALUE in an operand of the CASE predicate's comparison       head true, base false (no arith->pred)
 *   (c) T_NEXT_VALUE in an operand of a TYPE_FUNC (ELT / INSERT)            head true, base false (arith only)
 *   (c') TYPE_FUNC under arithmetic, a stored procedure call (TYPE_SP)       head true, base false
 *   no side effect: columns, literals, CASE over columns, functions over columns, NULL      false on both
 *   boundary: a scalar subquery (TYPE_CONSTANT + xasl) is not descended into -- the question is about this
 *   tree's nodes; a fetch draws the subquery's serials when it runs it (current behaviour, both sides)
 *
 * Every case is [contract]: base 71fa3bcf84 FAILs (b2), (c), (c') -- the change the PR intends.
 * Nothing is executed: trees are built in memory and only walked. No seam, no hooks (the function is extern).
 */
#include "catch.hpp"

#include "dbtype.h"
#include "regu_var.hpp"
#include "xasl.h"
#include "xasl_predicate.hpp"
#include "expr_compile.h"

#include <cstring>

static_assert (sizeof (XASL_NODE) <= 4096, "arena::xasl_mem holds one XASL_NODE per slot");

namespace
{
  /* storage for the nodes of one case; zero-filled like regu_alloc () leaves them */
  struct arena
  {
    REGU_VARIABLE regu[24];
    ARITH_TYPE arith[12];
    PRED_EXPR pred[8];
    FUNCTION_TYPE func[4];
    regu_variable_list_node list[12];
    alignas (16) char xasl_mem[2][4096];
    alignas (16) char sp_mem[2][1024];
    int n_regu = 0, n_arith = 0, n_pred = 0, n_func = 0, n_list = 0, n_xasl = 0, n_sp = 0;

    arena ()
    {
      memset ((void *) regu, 0, sizeof (regu));
      memset ((void *) arith, 0, sizeof (arith));
      memset ((void *) pred, 0, sizeof (pred));
      memset ((void *) func, 0, sizeof (func));
      memset ((void *) list, 0, sizeof (list));
      memset (xasl_mem, 0, sizeof (xasl_mem));
      memset (sp_mem, 0, sizeof (sp_mem));
    }

    REGU_VARIABLE *column ()
    {
      REGU_VARIABLE *r = &regu[n_regu++];
      r->type = TYPE_ATTR_ID;
      return r;
    }

    REGU_VARIABLE *literal ()
    {
      REGU_VARIABLE *r = &regu[n_regu++];
      r->type = TYPE_DBVAL;
      return r;
    }

    REGU_VARIABLE *arith_node (OPERATOR_TYPE op, REGU_VARIABLE *l, REGU_VARIABLE *rr, PRED_EXPR *p,
			       REGU_VARIABLE *third = NULL)
    {
      REGU_VARIABLE *r = &regu[n_regu++];
      ARITH_TYPE *a = &arith[n_arith++];
      a->opcode = op;
      a->leftptr = l;
      a->rightptr = rr;
      a->thirdptr = third;
      a->pred = p;
      r->type = TYPE_INARITH;
      r->value.arithptr = a;
      return r;
    }

    /* s.next_value: pt_to_regu_variable () makes T_NEXT_VALUE with the serial OID in leftptr and the cache count
     * in rightptr (both constants) */
    REGU_VARIABLE *next_value ()
    {
      return arith_node (T_NEXT_VALUE, literal (), literal (), NULL);
    }

    PRED_EXPR *comp (REGU_VARIABLE *l, REGU_VARIABLE *rr, REL_OP op)
    {
      PRED_EXPR *p = &pred[n_pred++];
      p->type = T_EVAL_TERM;
      p->pe.m_eval_term.et_type = T_COMP_EVAL_TERM;
      p->pe.m_eval_term.et.et_comp.lhs = l;
      p->pe.m_eval_term.et.et_comp.rhs = rr;
      p->pe.m_eval_term.et.et_comp.rel_op = op;
      return p;
    }

    PRED_EXPR *conj (PRED_EXPR *l, PRED_EXPR *rr)
    {
      PRED_EXPR *p = &pred[n_pred++];
      p->type = T_PRED;
      p->pe.m_pred.lhs = l;
      p->pe.m_pred.rhs = rr;
      p->pe.m_pred.bool_op = B_AND;
      return p;
    }

    /* a TYPE_FUNC regu: funcp->operand is a REGU_VARIABLE_LIST whose nodes hold the operand by value
     * (pt_to_regu_variable () -> pt_function_to_regu ()); the copies below are what the walker reads */
    REGU_VARIABLE *function (FUNC_CODE code, std::initializer_list<REGU_VARIABLE *> ops)
    {
      REGU_VARIABLE *r = &regu[n_regu++];
      FUNCTION_TYPE *f = &func[n_func++];
      REGU_VARIABLE_LIST prev = NULL;
      for (REGU_VARIABLE *op : ops)
	{
	  regu_variable_list_node *n = &list[n_list++];
	  memcpy ((void *) &n->value, (void *) op, sizeof (REGU_VARIABLE));
	  if (prev == NULL)
	    {
	      f->operand = n;
	    }
	  else
	    {
	      prev->next = n;
	    }
	  prev = n;
	}
      f->ftype = code;
      r->type = TYPE_FUNC;
      r->value.funcp = f;
      return r;
    }

    REGU_VARIABLE *stored_procedure ()
    {
      REGU_VARIABLE *r = &regu[n_regu++];
      r->type = TYPE_SP;
      r->value.sp_ptr = (decltype (r->value.sp_ptr)) sp_mem[n_sp++];	/* the walker reads the type only */
      return r;
    }

    /* (SELECT s.next_value FROM db_root): pt_make_regu_subquery () -- TYPE_CONSTANT with the subquery linked */
    REGU_VARIABLE *scalar_subquery ()
    {
      REGU_VARIABLE *r = &regu[n_regu++];
      r->type = TYPE_CONSTANT;
      r->xasl = (XASL_NODE *) xasl_mem[n_xasl++];
      return r;
    }
  };
}

/* ================================================================ no side effect */

TEST_CASE ("PR9294 control: a tree without a side-effect node is false -- arithmetic over columns, a CASE over "
	   "columns, a function over columns, NULL", "[contract]")
{
  arena a;
  REGU_VARIABLE *sum = a.arith_node (T_ADD, a.column (), a.literal (), NULL);
  PRED_EXPR *gt = a.comp (a.column (), a.literal (), R_GT);
  REGU_VARIABLE *cs = a.arith_node (T_CASE, a.column (), a.arith_node (T_MUL, a.column (), a.literal (), NULL), gt);
  REGU_VARIABLE *fn = a.function (F_ELT, { a.literal (), a.column (), a.column () });
  REGU_VARIABLE *nested = a.arith_node (T_CONCAT, fn, cs, NULL);

  CHECK_FALSE (expr_regu_has_side_effect (NULL));
  CHECK_FALSE (expr_regu_has_side_effect (a.column ()));
  CHECK_FALSE (expr_regu_has_side_effect (a.literal ()));
  CHECK_FALSE (expr_regu_has_side_effect (sum));
  CHECK_FALSE (expr_regu_has_side_effect (cs));
  CHECK_FALSE (expr_regu_has_side_effect (fn));
  CHECK_FALSE (expr_regu_has_side_effect (nested));
}

TEST_CASE ("PR9294 control: an arithmetic node with a NULL arithptr is false", "[contract]")
{
  arena a;
  REGU_VARIABLE *r = &a.regu[a.n_regu++];
  r->type = TYPE_INARITH;
  r->value.arithptr = NULL;
  CHECK_FALSE (expr_regu_has_side_effect (r));
}

/* ================================================================ (a) arithmetic */

TEST_CASE ("PR9294 (a): s.next_value itself and as the left operand of arithmetic (s.next_value + 1) is true",
	   "[contract]")
{
  arena a;
  REGU_VARIABLE *nv = a.next_value ();
  REGU_VARIABLE *plus = a.arith_node (T_ADD, nv, a.literal (), NULL);
  REGU_VARIABLE *deep = a.arith_node (T_MUL, a.arith_node (T_SUB, a.column (), plus, NULL), a.literal (), NULL);

  CHECK (expr_regu_has_side_effect (nv));
  CHECK (expr_regu_has_side_effect (plus));
  CHECK (expr_regu_has_side_effect (deep));
}

TEST_CASE ("PR9294 (a) boundary: every operator expr_arith_side_effect () names, as the third operand of "
	   "arithmetic, is true; a neighbour opcode (T_ABS) is not", "[contract]")
{
  const OPERATOR_TYPE ops[] = { T_NEXT_VALUE, T_CURRENT_VALUE, T_INCR, T_DECR, T_RAND, T_RANDOM, T_DRAND,
				T_DRANDOM, T_SYS_GUID, T_DEFINE_VARIABLE, T_EVALUATE_VARIABLE
			      };
  for (OPERATOR_TYPE op : ops)
    {
      arena a;
      INFO ("opcode " << (int) op);
      REGU_VARIABLE *node = a.arith_node (op, a.literal (), a.literal (), NULL);
      /* SUBSTRING (c, 1, <node>): the third operand */
      REGU_VARIABLE *sub = a.arith_node (T_SUBSTRING, a.column (), a.literal (), NULL, node);
      CHECK (expr_regu_has_side_effect (sub));
    }
  arena a;
  REGU_VARIABLE *sub = a.arith_node (T_SUBSTRING, a.column (), a.literal (), NULL,
				     a.arith_node (T_ABS, a.column (), NULL, NULL));
  CHECK_FALSE (expr_regu_has_side_effect (sub));
}

/* ================================================================ (b) CASE */

TEST_CASE ("PR9294 (b1): s.next_value in a CASE result branch -- THEN (leftptr) or ELSE (rightptr) -- is true",
	   "[contract]")
{
  /* CASE WHEN c > 0 THEN s.next_value ELSE 0 END ; CASE WHEN c > 0 THEN 0 ELSE s.next_value + 1 END */
  arena a;
  REGU_VARIABLE *then_nv = a.arith_node (T_CASE, a.next_value (), a.literal (), a.comp (a.column (), a.literal (),
				   R_GT));
  REGU_VARIABLE *else_nv = a.arith_node (T_CASE, a.literal (),
					 a.arith_node (T_ADD, a.next_value (), a.literal (), NULL),
					 a.comp (a.column (), a.literal (), R_GT));

  CHECK (expr_regu_has_side_effect (then_nv));
  CHECK (expr_regu_has_side_effect (else_nv));
}

TEST_CASE ("PR9294 (b2): s.next_value in an operand of the CASE predicate's comparison is true (base: false -- the "
	   "old walk never read arith->pred)", "[contract]")
{
  /* CASE WHEN s.next_value > 10 THEN 'a' ELSE 'b' END: fetch_op_case () evaluates arith->pred through eval_pred ()
   * on every row and draws the serial there, though neither branch holds it */
  arena a;
  PRED_EXPR *lhs_nv = a.comp (a.next_value (), a.literal (), R_GT);
  REGU_VARIABLE *cs = a.arith_node (T_CASE, a.literal (), a.literal (), lhs_nv);
  /* ... WHEN c = 1 AND 10 < s.next_value THEN: the right operand, under a conjunction */
  PRED_EXPR *rhs_nv = a.conj (a.comp (a.column (), a.literal (), R_EQ), a.comp (a.literal (), a.next_value (), R_LT));
  REGU_VARIABLE *cs2 = a.arith_node (T_CASE, a.column (), a.column (), rhs_nv);

  CHECK (expr_regu_has_side_effect (cs));
  CHECK (expr_regu_has_side_effect (cs2));
}

TEST_CASE ("PR9294 (b2) boundary: the same CASE one level down -- (CASE WHEN s.next_value > 10 THEN 1 ELSE 0 END) + c "
	   "-- and under IF / DECODE are true (base: false)", "[contract]")
{
  arena a;
  REGU_VARIABLE *cs = a.arith_node (T_CASE, a.literal (), a.literal (),
				    a.comp (a.next_value (), a.literal (), R_GT));
  REGU_VARIABLE *plus = a.arith_node (T_ADD, cs, a.column (), NULL);
  REGU_VARIABLE *iff = a.arith_node (T_IF, a.literal (), a.literal (), a.comp (a.literal (), a.next_value (), R_EQ));
  REGU_VARIABLE *dec = a.arith_node (T_DECODE, a.literal (), a.literal (),
				     a.comp (a.next_value (), a.literal (), R_EQ));

  CHECK (expr_regu_has_side_effect (plus));
  CHECK (expr_regu_has_side_effect (iff));
  CHECK (expr_regu_has_side_effect (dec));
}

/* ================================================================ (c) functions, procedures */

TEST_CASE ("PR9294 (c): s.next_value in an operand of a TYPE_FUNC (ELT (1, s.next_value), INSERT (c, 1, 1, "
	   "s.next_value)) is true (base: false -- the old walk stopped at a non-arithmetic node)", "[contract]")
{
  arena a;
  REGU_VARIABLE *elt = a.function (F_ELT, { a.literal (), a.next_value () });
  REGU_VARIABLE *ins = a.function (F_INSERT_SUBSTRING, { a.column (), a.literal (), a.literal (),
				   a.arith_node (T_ADD, a.next_value (), a.literal (), NULL)
						       });

  CHECK (expr_regu_has_side_effect (elt));
  CHECK (expr_regu_has_side_effect (ins));
}

TEST_CASE ("PR9294 (c) boundary: a function under arithmetic -- ELT (1, s.next_value) || 'x' -- and a stored "
	   "procedure call are true (base: false)", "[contract]")
{
  arena a;
  REGU_VARIABLE *cat = a.arith_node (T_CONCAT, a.function (F_ELT, { a.literal (), a.next_value () }), a.literal (),
				     NULL);
  REGU_VARIABLE *sp = a.stored_procedure ();
  REGU_VARIABLE *sp_plus = a.arith_node (T_ADD, a.column (), sp, NULL);

  CHECK (expr_regu_has_side_effect (cat));
  CHECK (expr_regu_has_side_effect (sp));
  CHECK (expr_regu_has_side_effect (sp_plus));
}

/* ================================================================ boundary: subqueries */

TEST_CASE ("PR9294 current: a scalar subquery is not descended into -- (SELECT s.next_value) + c is false on both "
	   "sides (the walker reads this tree's nodes; the subquery's list is another XASL)", "[contract]")
{
  arena a;
  REGU_VARIABLE *sq = a.scalar_subquery ();
  REGU_VARIABLE *plus = a.arith_node (T_ADD, sq, a.column (), NULL);

  CHECK_FALSE (expr_regu_has_side_effect (sq));
  CHECK_FALSE (expr_regu_has_side_effect (plus));
}
