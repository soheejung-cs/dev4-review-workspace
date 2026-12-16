/* unitseam appendix for src/query/xasl_cache.c (PR#9246, CBRD-28903): the recompile threshold is TU-static.
 *
 *   xcache_is_size_changed ()               |current - compiled| > min + 0.2 * compiled
 *   xcache_check_recompilation_threshold () the 360 s gate, the sizes the server read at insert, and what it does
 *                                           when one class is over: a query with plan variants is removed
 *                                           (xcache_remove_query -> xcache_invalidate_entries), any other entry is
 *                                           marked request-recompile
 *
 * xcache_invalidate_entries and xcache_entry_set_request_recompile_flag are seams: test.cpp records the calls.
 * catalog_get_class_info / catalog_free_class_info are not in this TU; test.cpp defines them. */
bool
unitseam_rt_size_changed (long long compiled, long long current, int min_change)
{
  return xcache_is_size_changed (compiled, current, min_change);
}

int
unitseam_rt_flag_mark_deleted (void)
{
  return XCACHE_ENTRY_MARK_DELETED;
}

int
unitseam_rt_timediff (void)
{
  return XCACHE_RT_TIMEDIFF_IN_SEC;
}

/* the query sha1 the removal passes (xcache_entry_print_query_sha1 of the entry) */
void
unitseam_rt_print_query_sha1 (XASL_CACHE_ENTRY * e, char *out45)
{
  xcache_entry_print_query_sha1 (e, out45);
}

bool
unitseam_rt_check (XASL_CACHE_ENTRY * e)
{
  return xcache_check_recompilation_threshold (NULL, e);
}

void *
unitseam_rt_of_query_checker (void)
{
  return (void *) xcache_entry_is_of_query_sha1;
}
