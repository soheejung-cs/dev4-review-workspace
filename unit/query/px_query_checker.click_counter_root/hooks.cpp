/* appended to src/query/parallel/px_query_execute/px_query_checker.cpp (same TU): run the namespace-local
 * xasl_checker::is_parallel_executable () directly, without the flagging check_parallel_subquery_possible ()
 * does around it. Compiles at the PR head and at base alike (only the public method is used). */
bool
unitseam_pxq_is_parallel_executable (XASL_NODE *xasl)
{
  parallel_query_execute::xasl_checker checker;
  return checker.is_parallel_executable (xasl);
}
