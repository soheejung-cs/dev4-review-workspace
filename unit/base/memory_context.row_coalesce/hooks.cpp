/* ---- memory_context.row_coalesce hooks: the range's state, reached from the test (same TU) ---- */
size_t
memctx_hook_fresh_slots (void)
{
  size_t n;

  pthread_mutex_lock (&memctx_Backend_lock);
  n = memctx_Backend.nslots - memctx_Backend.hwm;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}

size_t
memctx_hook_range_slots (void)
{
  return memctx_Backend.nslots;
}

bool
memctx_hook_general_dirty (void)
{
  bool dirty;

  pthread_mutex_lock (&memctx_Backend_lock);
  dirty = memctx_Backend.general_dirty;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return dirty;
}

INT64
memctx_hook_refusals (void)
{
  INT64 n;

  pthread_mutex_lock (&memctx_Backend_lock);
  n = memctx_Backend.refusals;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}
