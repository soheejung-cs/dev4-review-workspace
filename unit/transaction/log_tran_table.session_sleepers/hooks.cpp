/*
 * unitseam appendix for src/transaction/log_tran_table.c (compiled at the end of that TU, SERVER_MODE) - for
 * unit/transaction/log_tran_table.session_sleepers.
 *
 * logtb_interrupt_session_sleeper_mapfunc () is static: the test reaches it through this wrapper, with the same
 * arguments thread_get_manager ()->map_entries () gives it in logtb_interrupt_session_sleepers ().
 */
/* PR#9416 (CBRD-29240) gave the function the client_id of the interrupted transaction: both forms are called here, so the
 * suite runs on revisions before and after it */
static void
unitseam_call_mapfunc (void (*func) (THREAD_ENTRY &, bool &, THREAD_ENTRY *, SESSION_ID), THREAD_ENTRY & thread_ref,
		       bool & stop_mapper, THREAD_ENTRY * caller_thread, SESSION_ID session_id, int client_id)
{
  (void) client_id;
  func (thread_ref, stop_mapper, caller_thread, session_id);
}

static void
unitseam_call_mapfunc (void (*func) (THREAD_ENTRY &, bool &, THREAD_ENTRY *, SESSION_ID, int), THREAD_ENTRY & thread_ref,
		       bool & stop_mapper, THREAD_ENTRY * caller_thread, SESSION_ID session_id, int client_id)
{
  func (thread_ref, stop_mapper, caller_thread, session_id, client_id);
}

void
unitseam_session_sleeper_mapfunc (THREAD_ENTRY & thread_ref, THREAD_ENTRY * caller_thread, SESSION_ID session_id,
				  int client_id)
{
  bool stop_mapper = false;

  unitseam_call_mapfunc (logtb_interrupt_session_sleeper_mapfunc, thread_ref, stop_mapper, caller_thread, session_id,
			 client_id);
}
