/* unitseam appendix to src/query/query_executor.c (same TU): calls the static judgments of PR#9211 on blocks that
 * test.cpp builds by hand.  qexec_execute_mainblock_internal () calls qexec_spec_reads_list_once () for a block whose
 * main scan reads a list, before its aptr list runs, and stores the answer in the subquery's orderby_stream_reader. */
XASL_NODE *
unitseam_spec_reads_list_once (XASL_NODE * xasl)
{
  return qexec_spec_reads_list_once (xasl);
}

bool
unitseam_scan_blocks_rewind_root (XASL_NODE * xasl)
{
  return qexec_scan_blocks_rewind_root (xasl);
}
