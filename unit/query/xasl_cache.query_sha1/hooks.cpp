/* unitseam appendix for src/query/xasl_cache.c (PR#9224, CBRD-28902): the sha1 of a query that its base entry and its
 * bind-value plan variants share, and the removal of a query by the sha1 of any of its entries.
 *
 *   xcache_entry_print_query_sha1 ()   (TU-static, new) the sha1 of the hash text without the variant key
 *   xcache_entry_is_of_query_sha1 ()   (TU-static, new) the invalidate check: the entry's query sha1 = the argument
 *   xcache_entry_is_related_to_sha1 () (TU-static, both revisions) the entry's own sha1 = the argument
 *   xcache_remove_by_sha1 ()           (extern) find step over the hash map, then xcache_invalidate_entries ()
 *
 * The suite also runs at the base (6c2db3e6a), where the two new functions do not exist. Every reference to them is
 * written ::name inside a template: qualified lookup consults the using-directive for unitseam_absent only when the
 * global namespace declares no such name, so the real function is called where it exists and the fallback (returning
 * absent_t) where it does not (same device as query/expr_batch.minmax_extremum).
 *
 * The hash-map iterator is replaced (explicit specialization, declared in iter_seam.h by -include): it walks the array
 * unitseam_qs_set_entries () gives. xcache_invalidate_entries is a seam (test.cpp). */
#include <type_traits>
#include <utility>

namespace unitseam_absent
{
  struct absent_t
  {
  };
  template <typename... A> absent_t xcache_entry_print_query_sha1 (A &&...);
  template <typename... A> absent_t xcache_entry_is_of_query_sha1 (A &&...);
}
using namespace unitseam_absent;

/* ---- the fake hash map: an array of entries, walked in order ---- */
static XASL_CACHE_ENTRY **unitseam_qs_entries = NULL;
static int unitseam_qs_n = 0;
static int unitseam_qs_pos = 0;
static int unitseam_qs_iter_made = 0;
static int unitseam_qs_iterate_calls = 0;
static int unitseam_qs_iterate_nulls = 0;

namespace cubthread
{
  template <>
  lockfree_hashmap<xasl_id, xasl_cache_ent>::iterator::iterator (cubthread::entry * thread_p,
								    lockfree_hashmap<xasl_id, xasl_cache_ent> &map)
    : m_map (map)
    , m_old_iter ()
    , m_new_iter ()
  {
    (void) thread_p;
    unitseam_qs_pos = 0;
    unitseam_qs_iter_made++;
  }

  template <>
  xasl_cache_ent *
  lockfree_hashmap<xasl_id, xasl_cache_ent>::iterator::iterate ()
  {
    unitseam_qs_iterate_calls++;
    if (unitseam_qs_pos >= unitseam_qs_n)
      {
	unitseam_qs_iterate_nulls++;
	return NULL;
      }
    return unitseam_qs_entries[unitseam_qs_pos++];
  }

  template <>
  void
  lockfree_hashmap<xasl_id, xasl_cache_ent>::iterator::restart ()
  {
    unitseam_qs_pos = 0;
  }
}

void
unitseam_qs_set_entries (XASL_CACHE_ENTRY ** entries, int n)
{
  unitseam_qs_entries = entries;
  unitseam_qs_n = n;
  unitseam_qs_pos = 0;
  unitseam_qs_iter_made = 0;
  unitseam_qs_iterate_calls = 0;
  unitseam_qs_iterate_nulls = 0;
}

void
unitseam_qs_iter_counts (int *made, int *calls, int *nulls)
{
  *made = unitseam_qs_iter_made;
  *calls = unitseam_qs_iterate_calls;
  *nulls = unitseam_qs_iterate_nulls;
}

void
unitseam_qs_enable (bool on)
{
  xcache_Enabled = on;
}

/* ---- the checks ---- */
bool
unitseam_qs_related (XASL_CACHE_ENTRY * e, const char *sha1)
{
  return xcache_entry_is_related_to_sha1 (e, sha1);
}

void *
unitseam_qs_related_fn (void)
{
  return (void *) xcache_entry_is_related_to_sha1;
}

template <typename E>
static bool
unitseam_qs_print_t (E * e, char *out45)
{
  using R = decltype (::xcache_entry_print_query_sha1 (e, out45));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      return false;
    }
  else
    {
      ::xcache_entry_print_query_sha1 (e, out45);
      return true;
    }
}

/* false at a revision without xcache_entry_print_query_sha1 */
bool
unitseam_qs_print (XASL_CACHE_ENTRY * e, char *out45)
{
  return unitseam_qs_print_t<XASL_CACHE_ENTRY> (e, out45);
}

template <typename E>
static int
unitseam_qs_is_of_t (E * e, const char *sha1)
{
  using R = decltype (::xcache_entry_is_of_query_sha1 (e, (const void *) sha1));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      return -1;
    }
  else
    {
      return ::xcache_entry_is_of_query_sha1 (e, (const void *) sha1) ? 1 : 0;
    }
}

/* -1 at a revision without xcache_entry_is_of_query_sha1 */
int
unitseam_qs_is_of (XASL_CACHE_ENTRY * e, const char *sha1)
{
  return unitseam_qs_is_of_t<XASL_CACHE_ENTRY> (e, sha1);
}
