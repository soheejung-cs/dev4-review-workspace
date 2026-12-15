/* ---- memory_context.budget hooks: the shared counters as they are, without the calling thread's flush ---- */
INT64
memctx_hook_server_reserved_raw (void)
{
  return memctx_Server_reserved.value;
}

INT64
memctx_hook_server_in_use_raw (void)
{
  return memctx_Server_in_use.value;
}

INT64
memctx_hook_server_cached_raw (void)
{
  return memctx_Server_cached.value;
}
