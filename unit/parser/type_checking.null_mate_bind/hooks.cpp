/* appended to src/parser/type_checking.c (same TU): pt_coerce_expression_argument () is static there. */
int
ut_coerce_arg (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE ** arg, PT_TYPE_ENUM def_type)
{
  return pt_coerce_expression_argument (parser, expr, arg, def_type, NULL);
}
