/* unitseam forced include (suite.json cflags "-include .../iter_seam.h") for src/query/xasl_cache.c, suite
 * query/xasl_cache.query_sha1 (PR#9224, CBRD-28902).
 *
 * xcache_remove_by_sha1 () walks the XASL cache hash map itself (xcache_hashmap_iterator) before it calls
 * xcache_invalidate_entries (). The iterator is a member of a class template (thread_lockfree_hash_map.hpp), so
 * unitseam's weak seam cannot reach it. An explicit specialization for the one instantiation the TU uses
 * (lockfree_hashmap<xasl_id, xasl_cache_ent>) must be declared before the TU's first use -- this file is put in front
 * of every translation unit by -include; the definitions are in hooks.cpp (appended to the TU), and they walk an array
 * of entries the test sets instead of the lock-free hash table (no transaction system, no thread entry).
 *
 * The TU includes xasl_cache.h first too, so including it here first changes nothing in the TU's include order. */
#ifndef UNITSEAM_XCACHE_ITER_SEAM_H
#define UNITSEAM_XCACHE_ITER_SEAM_H

#if defined (__cplusplus) && defined (SERVER_MODE)
#include "xasl_cache.h"
#include "thread_lockfree_hash_map.hpp"

namespace cubthread
{
  template <>
  lockfree_hashmap<xasl_id, xasl_cache_ent>::iterator::iterator (cubthread::entry * thread_p,
								    lockfree_hashmap<xasl_id, xasl_cache_ent> &map);
  template <> xasl_cache_ent *lockfree_hashmap<xasl_id, xasl_cache_ent>::iterator::iterate ();
  template <> void lockfree_hashmap<xasl_id, xasl_cache_ent>::iterator::restart ();
}
#endif

#endif /* UNITSEAM_XCACHE_ITER_SEAM_H */
