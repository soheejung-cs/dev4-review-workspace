/* unitseam appendix: work_memory.c test hooks (same TU, reaches static globals) */
void
wm_test_set_cfg (size_t target, int policy, bool initialized)
{
  g_wm_cfg.target_bytes = target;
  g_wm_cfg.policy = policy;
  g_wm_cfg.initialized = initialized;
}

void
wm_test_reset_counters (void)
{
  g_wm_grant.active_workareas = 0;
  g_wm_grant.granted_bytes = 0;
  g_wm_grant.heap_backed_used_bytes = 0;
  g_wm_bound.global_bound = 0;
  g_wm_bound.last_active = 0;
  g_wm_bound.last_untunable = 0;
}

int64_t
wm_test_active (void)
{
  return g_wm_grant.active_workareas;
}

int64_t
wm_test_granted (void)
{
  return g_wm_grant.granted_bytes;
}

int64_t
wm_test_heap_backed (void)
{
  return g_wm_grant.heap_backed_used_bytes;
}
