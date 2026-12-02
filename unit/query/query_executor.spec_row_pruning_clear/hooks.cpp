/* unitseam appendix to src/query/query_executor.c (same TU): calls the static qexec_clear_access_spec_list () on a
 * spec list test.cpp builds by hand. Its callers are qexec_clear_xasl () (except_trace false) and
 * qexec_clear_xasl_for_parallel_aptr () (except_trace true, the parallel aptr task's own block). */
int
unitseam_clear_access_spec_list (THREAD_ENTRY * thread_p, XASL_NODE * xasl, ACCESS_SPEC_TYPE * list,
				 bool except_trace, bool for_parallel_aptr)
{
  return qexec_clear_access_spec_list (thread_p, xasl, list, true, except_trace, for_parallel_aptr);
}
