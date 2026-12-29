/* unitseam appendix to src/query/query_executor.c (same TU): calls the static qexec_orderby_can_stream () of PR#9211,
 * which qexec_orderby_distinct_by_sorting () asks with the block's list_id when the sort ends (the push path passes
 * the list the pushed rows did not go to). */
bool
unitseam_orderby_can_stream (THREAD_ENTRY * thread_p, XASL_NODE * xasl, int limit)
{
  return qexec_orderby_can_stream (thread_p, xasl, limit);
}
