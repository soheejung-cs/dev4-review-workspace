/* appended to src/query/scan_manager.c: the test reaches the row window's start and close (static) through these */
void
ut_scan_memctx_start (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  /* what scan_start_scan () does first for the scan's data filter */
  scan_memctx_start (thread_p, scan_id);
}

void
ut_scan_memctx_close (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  /* what scan_close_scan () does last */
  scan_memctx_close (thread_p, scan_id);
}
