/*
 * CBRD-28848 phase 1 -- which data filters may evaluate in a row context: values the row does not produce
 * (src/query/query_evaluator.c eval_pred_row_ctx_eligible, server).
 *
 * The walk admits a filter only when nothing its evaluation allocates is read after the next row's rewind.  A value
 * of an outer row or a subquery's result (TYPE_CONSTANT) may be a collection that still holds its disk image: its
 * first access unpacks it and the image stays with that value, which outlives the row (CTP bug_bts_7769.sql:
 * `k = SOME (i.key_attrs)` in a correlated SEQUENCE subquery crashed on the rewound image).  So such a value must have
 * a flat type.  A constant of the plan (TYPE_DBVAL) and a host variable (TYPE_POS_VALUE) are unpacked in full when
 * they are read (or_unpack_value ()), so an IN list -- `a = SOME {1, 2, 3}` -- stays eligible.
 *
 *   W1  [contract] attribute = outer column of a flat type (integer, varchar): eligible
 *   W2  [contract] the CTP shape: OID = SOME (outer column of a sequence type): not eligible
 *   W3  [contract] an IN list: attribute = SOME (a constant sequence of the plan): eligible
 *   W4  [contract] outer collection on either side of a comparison, a host variable, a constant: only the outer
 *       collection is refused
 *   W5  [contract] outer column without a domain: refused; of an unknown (NULL) type: eligible (the unpack itself
 *       takes the private heap, set_tform_disk_set ())
 *   W6  [contract] the chain: one refused term refuses the whole filter, under AND, OR and NOT
 *
 * Real code: query_evaluator.c (unit under test), object_domain.c, object_primitive.c, db_macro.c (domains, values).
 * The predicates are built by hand: what the walk reads is the tree's shape and its regu types and domains.
 */
#include "catch.hpp"

#include "dbtype.h"
#include "object_domain.h"
#include "query_evaluator.h"
#include "regu_var.hpp"
#include "xasl_predicate.hpp"
#include "system_parameter.h"

#include <cstring>
#include <deque>

SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };

static std::deque<regu_variable_node> g_regus;
static std::deque<cubxasl::pred_expr> g_preds;
static DB_VALUE g_outer[8];

static regu_variable_node *
regu (REGU_DATATYPE type, TP_DOMAIN * domain)
{
  g_regus.emplace_back ();
  regu_variable_node *r = &g_regus.back ();
  r->type = type;
  r->flags = 0;
  r->domain = domain;
  r->vfetch_to = nullptr;
  r->xasl = nullptr;
  memset (&r->value, 0, sizeof (r->value));
  return r;
}

static regu_variable_node *
attr (DB_TYPE type)
{
  regu_variable_node *r = regu (TYPE_ATTR_ID, tp_domain_resolve_default (type));
  r->value.attr_descr.type = type;
  return r;
}

/* a column of an outer row: the outer's value list slot */
static regu_variable_node *
outer (TP_DOMAIN * domain, int slot)
{
  regu_variable_node *r = regu (TYPE_CONSTANT, domain);
  r->value.dbvalptr = &g_outer[slot];
  return r;
}

static cubxasl::pred_expr *
comp (regu_variable_node * l, REL_OP op, regu_variable_node * r)
{
  g_preds.emplace_back ();
  cubxasl::pred_expr *p = &g_preds.back ();
  memset (&p->pe, 0, sizeof (p->pe));
  p->type = T_EVAL_TERM;
  p->pe.m_eval_term.et_type = T_COMP_EVAL_TERM;
  p->pe.m_eval_term.et.et_comp.lhs = l;
  p->pe.m_eval_term.et.et_comp.rhs = r;
  p->pe.m_eval_term.et.et_comp.rel_op = op;
  return p;
}

static cubxasl::pred_expr *
some (regu_variable_node * item, regu_variable_node * set)
{
  g_preds.emplace_back ();
  cubxasl::pred_expr *p = &g_preds.back ();
  memset (&p->pe, 0, sizeof (p->pe));
  p->type = T_EVAL_TERM;
  p->pe.m_eval_term.et_type = T_ALSM_EVAL_TERM;
  p->pe.m_eval_term.et.et_alsm.elem = item;
  p->pe.m_eval_term.et.et_alsm.elemset = set;
  p->pe.m_eval_term.et.et_alsm.eq_flag = F_SOME;
  p->pe.m_eval_term.et.et_alsm.rel_op = R_EQ;
  return p;
}

static cubxasl::pred_expr *
both (cubxasl::pred_expr * l, BOOL_OP op, cubxasl::pred_expr * r)
{
  g_preds.emplace_back ();
  cubxasl::pred_expr *p = &g_preds.back ();
  memset (&p->pe, 0, sizeof (p->pe));
  p->type = T_PRED;
  p->pe.m_pred.lhs = l;
  p->pe.m_pred.rhs = r;
  p->pe.m_pred.bool_op = op;
  return p;
}

static cubxasl::pred_expr *
negate (cubxasl::pred_expr * t)
{
  g_preds.emplace_back ();
  cubxasl::pred_expr *p = &g_preds.back ();
  memset (&p->pe, 0, sizeof (p->pe));
  p->type = T_NOT_TERM;
  p->pe.m_not_term = t;
  return p;
}

static TP_DOMAIN *
seq ()
{
  return &tp_Sequence_domain;
}

TEST_CASE ("W1 outer column of a flat type", "[contract]")
{
  CHECK (eval_pred_row_ctx_eligible (comp (attr (DB_TYPE_INTEGER), R_EQ, outer (&tp_Integer_domain, 0))));
  CHECK (eval_pred_row_ctx_eligible (comp (attr (DB_TYPE_VARCHAR), R_EQ, outer (&tp_String_domain, 1))));
}

TEST_CASE ("W2 OID = SOME (outer sequence): the CTP shape", "[contract]")
{
  CHECK_FALSE (eval_pred_row_ctx_eligible (some (regu (TYPE_OID, &tp_Object_domain), outer (seq (), 2))));
  CHECK_FALSE (eval_pred_row_ctx_eligible (some (attr (DB_TYPE_INTEGER), outer (seq (), 2))));
}

TEST_CASE ("W3 an IN list of the plan stays eligible", "[contract]")
{
  regu_variable_node *list = regu (TYPE_DBVAL, seq ());
  db_value_domain_init (&list->value.dbval, DB_TYPE_SEQUENCE, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
  CHECK (eval_pred_row_ctx_eligible (some (attr (DB_TYPE_INTEGER), list)));
}

TEST_CASE ("W4 outer collections refused on either side, host variables and constants not", "[contract]")
{
  regu_variable_node *k = regu (TYPE_DBVAL, seq ());
  db_value_domain_init (&k->value.dbval, DB_TYPE_SEQUENCE, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
  CHECK_FALSE (eval_pred_row_ctx_eligible (comp (outer (seq (), 3), R_SUBSET, k)));
  CHECK_FALSE (eval_pred_row_ctx_eligible (comp (k, R_SUPERSET, outer (seq (), 3))));
  regu_variable_node *host = regu (TYPE_POS_VALUE, &tp_Integer_domain);
  host->value.val_pos = 0;
  CHECK (eval_pred_row_ctx_eligible (comp (attr (DB_TYPE_INTEGER), R_EQ, host)));
  regu_variable_node *host_set = regu (TYPE_POS_VALUE, seq ());
  host_set->value.val_pos = 1;
  CHECK (eval_pred_row_ctx_eligible (some (attr (DB_TYPE_INTEGER), host_set)));
}

TEST_CASE ("W5 outer column without a domain, of an unknown type", "[contract]")
{
  CHECK_FALSE (eval_pred_row_ctx_eligible (comp (attr (DB_TYPE_INTEGER), R_EQ, outer (nullptr, 4))));
  CHECK (eval_pred_row_ctx_eligible (comp (attr (DB_TYPE_INTEGER), R_EQ, outer (&tp_Null_domain, 4))));
}

TEST_CASE ("W6 one refused term refuses the filter", "[contract]")
{
  cubxasl::pred_expr *ok = comp (attr (DB_TYPE_INTEGER), R_EQ, outer (&tp_Integer_domain, 5));
  cubxasl::pred_expr *bad = some (regu (TYPE_OID, &tp_Object_domain), outer (seq (), 6));
  CHECK (eval_pred_row_ctx_eligible (both (ok, B_AND, comp (attr (DB_TYPE_VARCHAR), R_EQ, outer (&tp_String_domain,
										7)))));
  CHECK_FALSE (eval_pred_row_ctx_eligible (both (ok, B_AND, bad)));
  CHECK_FALSE (eval_pred_row_ctx_eligible (both (bad, B_OR, ok)));
  CHECK_FALSE (eval_pred_row_ctx_eligible (negate (bad)));
  CHECK (eval_pred_row_ctx_eligible (negate (ok)));
}
