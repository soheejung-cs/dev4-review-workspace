/* appended to xasl_cache.c: reach the TU's statics from the test */
void unitseam_xcache_enable (bool on) { xcache_Enabled = on; }
int unitseam_dir_pending (XASL_CACHE_ENTRY *e)
{
  int n = 0;
  if (e->bind_dir == NULL) return -1;
  for (int i = 0; i < e->bind_dir->next_variant; i++) n += e->bind_dir->resolved[i] ? 0 : 1;
  return n;
}

/* PR9055: put the entry in the states of a base entry being recompiled */
void unitseam_mark_recompiling (XASL_CACHE_ENTRY *e, bool on)
{
  if (on) e->xasl_id.cache_flag |= XCACHE_ENTRY_TO_BE_RECOMPILED;
  else e->xasl_id.cache_flag &= ~XCACHE_ENTRY_TO_BE_RECOMPILED;
}
bool unitseam_set_dir_pending (XASL_CACHE_ENTRY *e, bool on)
{
#if defined (XCACHE_BIND_VARIANT_HANDOVER_TRIES)
  e->bind_dir_pending = on;
  return true;
#else
  (void) e; (void) on;
  return false;			/* the revision has no hand-over (before PR9055) */
#endif
}
bool unitseam_has_dir (XASL_CACHE_ENTRY *e) { return e->bind_dir != NULL; }
