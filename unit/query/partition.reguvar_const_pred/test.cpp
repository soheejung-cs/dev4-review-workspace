/*
 * PR#8888 (CBRD-28561) -- partition_is_reguvar_const (), src/query/partition.c (server).
 *
 * Partition pruning computes the value side of a term with the partition key when partition_is_reguvar_const ()
 * takes it for a constant. develop (7249e2e4b) walked the operands of an arithmetic node (leftptr, rightptr,
 * thirdptr) but not its predicate (arithptr->pred, the condition of a CASE or IF), so a CASE whose condition reads a
 * column passed for a constant and pruning computed it with no row. The PR walks the predicate too
 * (partition_is_pred_const ()): constant only when every operand of every term is.
 *
 * Fixture: regu variables and predicates built by hand -- TYPE_DBVAL and TYPE_POS_VALUE are constants, a
 * TYPE_ATTR_ID without a cached value is a column. Nothing is evaluated.
 */
#include "catch.hpp"
#include "partition_sr.h"
#include "regu_var.hpp"
#include "xasl_predicate.hpp"
#include <cstring>

bool unitseam_partition_is_reguvar_const (const PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * regu);

static REGU_VARIABLE *
reg (REGU_DATATYPE type)
{
  REGU_VARIABLE *r = new regu_variable_node ();
  r->type = type;
  if (type == TYPE_ATTR_ID)
    {
      r->value.attr_descr.cache_dbvalp = NULL;
    }
  return r;
}

static REGU_VARIABLE *
arith (REGU_VARIABLE * left, REGU_VARIABLE * right, cubxasl::pred_expr * pred)
{
  REGU_VARIABLE *r = reg (TYPE_INARITH);
  r->value.arithptr = new arith_list_node ();
  r->value.arithptr->leftptr = left;
  r->value.arithptr->rightptr = right;
  r->value.arithptr->thirdptr = NULL;
  r->value.arithptr->pred = pred;
  return r;
}

static cubxasl::pred_expr *
comp (REGU_VARIABLE * lhs, REGU_VARIABLE * rhs)
{
  cubxasl::pred_expr *p = new cubxasl::pred_expr ();
  p->type = T_EVAL_TERM;
  p->pe.m_eval_term.et_type = T_COMP_EVAL_TERM;
  p->pe.m_eval_term.et.et_comp.lhs = lhs;
  p->pe.m_eval_term.et.et_comp.rhs = rhs;
  return p;
}

static cubxasl::pred_expr *
like (REGU_VARIABLE * src, REGU_VARIABLE * pattern)
{
  cubxasl::pred_expr *p = new cubxasl::pred_expr ();
  p->type = T_EVAL_TERM;
  p->pe.m_eval_term.et_type = T_LIKE_EVAL_TERM;
  p->pe.m_eval_term.et.et_like.src = src;
  p->pe.m_eval_term.et.et_like.pattern = pattern;
  p->pe.m_eval_term.et.et_like.esc_char = NULL;
  return p;
}

static cubxasl::pred_expr *
not_term (cubxasl::pred_expr * t)
{
  cubxasl::pred_expr *p = new cubxasl::pred_expr ();
  p->type = T_NOT_TERM;
  p->pe.m_not_term = t;
  return p;
}

static cubxasl::pred_expr *
and_pred (cubxasl::pred_expr * l, cubxasl::pred_expr * r)
{
  cubxasl::pred_expr *p = new cubxasl::pred_expr ();
  p->type = T_PRED;
  p->pe.m_pred.lhs = l;
  p->pe.m_pred.rhs = r;
  p->pe.m_pred.bool_op = B_AND;
  return p;
}

static PRUNING_CONTEXT *
ctx ()
{
  static PRUNING_CONTEXT c;
  memset (&c, 0, sizeof (c));
  return &c;
}

TEST_CASE ("[contract] a CASE whose condition reads a column is no constant (base: taken for one)", "[contract]")
{
  /* CASE c1 WHEN 1 THEN 1 ELSE 2 END: the condition c1 = 1, the results constants */
  REGU_VARIABLE *c = arith (reg (TYPE_DBVAL), reg (TYPE_DBVAL), comp (reg (TYPE_ATTR_ID), reg (TYPE_DBVAL)));
  CHECK_FALSE (unitseam_partition_is_reguvar_const (ctx (), c));
  /* the same CASE under arithmetic: (CASE ... END) + 0 */
  CHECK_FALSE (unitseam_partition_is_reguvar_const (ctx (), arith (c, reg (TYPE_DBVAL), NULL)));
}

TEST_CASE ("[contract] a CASE over constants and host variables stays a constant, so it still prunes", "[contract]")
{
  /* CASE WHEN ? = 1 THEN 3 ELSE 5 END */
  REGU_VARIABLE *c = arith (reg (TYPE_DBVAL), reg (TYPE_DBVAL), comp (reg (TYPE_POS_VALUE), reg (TYPE_DBVAL)));
  CHECK (unitseam_partition_is_reguvar_const (ctx (), c));
  /* an arithmetic node without a predicate, as before */
  CHECK (unitseam_partition_is_reguvar_const (ctx (), arith (reg (TYPE_DBVAL), reg (TYPE_POS_VALUE), NULL)));
}

TEST_CASE ("[contract] boundary: AND, NOT, LIKE without ESCAPE and IS NULL's missing side are walked", "[contract]")
{
  /* ? = 1 AND NOT (? LIKE 'a%'): constants everywhere, the missing ESCAPE skipped */
  cubxasl::pred_expr *all_const =
    and_pred (comp (reg (TYPE_POS_VALUE), reg (TYPE_DBVAL)), not_term (like (reg (TYPE_POS_VALUE), reg (TYPE_DBVAL))));
  CHECK (unitseam_partition_is_reguvar_const (ctx (), arith (reg (TYPE_DBVAL), reg (TYPE_DBVAL), all_const)));
  /* ? IS NULL: a comparison with no right side */
  CHECK (unitseam_partition_is_reguvar_const (ctx (), arith (reg (TYPE_DBVAL), reg (TYPE_DBVAL),
							     comp (reg (TYPE_POS_VALUE), NULL))));
  /* a column deep in the right side of an AND under NOT: ? = 1 AND NOT (c2 LIKE 'a%') */
  cubxasl::pred_expr *deep =
    and_pred (comp (reg (TYPE_POS_VALUE), reg (TYPE_DBVAL)), not_term (like (reg (TYPE_ATTR_ID), reg (TYPE_DBVAL))));
  CHECK_FALSE (unitseam_partition_is_reguvar_const (ctx (), arith (reg (TYPE_DBVAL), reg (TYPE_DBVAL), deep)));
}
