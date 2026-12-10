/* appended to query_rewrite_term.c (same TU): reach the static qo_converse_sarg_terms () from the test */
void
unitseam_converse_sarg_terms (PARSER_CONTEXT * parser, PT_NODE * where)
{
  qo_converse_sarg_terms (parser, where, false);	/* in_tree (CBRD-28450 #8857 etc.): a CNF term list */
}
