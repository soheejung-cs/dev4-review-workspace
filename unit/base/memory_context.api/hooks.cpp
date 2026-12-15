/* ---- memory_context.api hooks: the backend's switches, reached from the test (same TU) ---- */
size_t
memctx_hook_cache_cap (void)
{
  return memctx_Backend.cache_cap;
}

int
memctx_hook_state (void)
{
  return memctx_Backend.state;
}
