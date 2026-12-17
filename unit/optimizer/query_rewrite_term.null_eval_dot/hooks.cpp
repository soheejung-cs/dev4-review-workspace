/* unitseam appendix for unit/optimizer/query_rewrite_term.null_eval_dot -- appended to the end of
 * src/optimizer/rewriter/query_rewrite_term.c, so it reaches the static qo_null_eval () and the QO_NULL_EVAL_* macros. */

int
unit_null_eval_dot (PARSER_CONTEXT * parser, PT_NODE * node, UINTPTR spec_id)
{
  QO_NULL_TARGET target;

  target.spec_id = spec_id;
  target.name = NULL;
  return qo_null_eval (parser, node, &target);
}

int unit_null_eval_dot_unknown = QO_NULL_EVAL_UNKNOWN;
int unit_null_eval_dot_any = QO_NULL_EVAL_ANY;
