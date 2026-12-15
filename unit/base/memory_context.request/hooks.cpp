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

/* the cgroup walk on a tree the test builds (the real one reads /sys/fs/cgroup through os::cgroup) */
UINT64
memctx_hook_cgroup_limit_under (const char *mount, const char *mount_root, const char *group, const char *file)
{
  return memctx_cgroup_limit_under (mount, mount_root, group, file);
}
