/* ---- memory_context.request hooks: the request switches the backend keeps static, reached from the test (same TU) ---- */
void
memctx_hook_set_request_enabled (bool on)
{
  memctx_Request_enabled = on;
}

bool
memctx_hook_request_enabled (void)
{
  return memctx_Request_enabled;
}
