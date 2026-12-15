/*
 * CBRD-28848 phase 3 -- memoize's and the subquery cache's entries in contexts of their own (src/query/memoize.cpp,
 * src/query/subquery_cache.c) under the running execution's context.
 *
 *   M1  [contract] a storage with a context: its keys come from it (a child of the execution context);
 *       clear_memoize_storage () deletes it with the entries, nothing refused, nothing left live
 *   M2  [contract] the execution context goes first (an exit that did not clear the storage): its delete empties the
 *       storage and the storage forgets the context; the storage's later clear on another thread (a decache) touches
 *       no context and frees it
 *   M3  [contract] no execution context (a parallel worker's storage, which the main thread clears): no context, the
 *       keys from the fixed allocator as before
 *   M4  [contract] the trace's size: a storage with a context and one without, holding the same entries, have the
 *       same size (the allocator's link is left out)
 *   M5  [contract] the trace's size is develop's formula: an empty storage, with a context or without, reports the size
 *       of develop's members (a mirror of develop's declaration) and its table's buckets -- the grant, the trace flag
 *       and the context link (phases 2 and 3) left out
 *   M6  [contract] (PR#9229 review, G7-02) a storage whose context runs out mixes origins: the keys and values put
 *       before come from the context, those put after from the fixed allocator and malloc (alloc_key (),
 *       alloc_value ()); every entry is found again, and the clear gives each back by its address -- no chunk
 *       refused, no check failed, the context gone.  (A free routed the wrong way is a free () of a context's chunk
 *       or a context free of a malloc'd block: the case dies there.)  Last in the file: it uses the whole range up
 *       with GENERAL runs, which keep their kind.
 *   M7  [contract] (PR#9229 review comment 4924474671) a storage whose context is alive on another thread, cleared
 *       there against the contract (a release build; a debug build stops at the assert): the clearing thread deletes
 *       no context and destroys nothing, and the storage is destroyed and freed by the context's thread when the
 *       context goes -- before the fix nobody destroyed it (the object and its table leaked)
 *   C1  [contract] the subquery cache's size: its starting size leaves the grant and the link out -- the size of the
 *       cache's own fields, as before they existed (48 bytes: a mirror of the structure without them)
 *   C2  [contract] a subquery cache under an execution context: a child context; sq_cache_destroy () deletes it; the
 *       execution context going first empties the table and the cache forgets the context, and the destroy that
 *       follows touches no context
 *
 * Real code: memory_context.c (TU), memoize.cpp (extra: memoize::storage, clear_memoize_storage ()),
 * subquery_cache.c (extra: sq_cache_initialize (), sq_cache_destroy ()), memory_hash.c (extra: mht_*).  Faked:
 * memctx_get_thread_state () (thread_local), memctx_check_failed () (counts), memctx_debug_log_bypass () (no log),
 * memctx_server_work_mem_limit () (64 GiB), db_change_private_heap () (no heap), cubthread::get_entry () (passed
 * along only), the fixed heap of mht (malloc), prm_Def (max_subquery_cache_size 2 MB, er_log_debug no).  Storages are
 * match-only with no key column (no DB_VALUE is copied), so no primitive type code runs; the caches hold no entry.
 * M6 alone has a key column and a value column, both INTEGER (object_primitive.c, db_macro.c, object_domain.c,
 * domain_rules.c as extras: the copies, the hash and the identity test of an INTEGER allocate nothing).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "memoize.hpp"
#include "subquery_cache.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "xasl.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

/* ---- fakes ---- */
static thread_local MEMCTX_THREAD tl_state;

MEMCTX_THREAD *
memctx_get_thread_state (cubthread::entry *)
{
  return &tl_state;
}

static std::atomic<int> g_check_failed {0};
static std::string g_last_check;

void
memctx_check_failed (const char *what, const void *)
{
  g_check_failed++;
  g_last_check = what;
}

void
memctx_debug_log_bypass (INT64, size_t)
{
}

uint64_t
memctx_server_work_mem_limit (void)
{
  return (uint64_t) 64 * 1024 * 1024 * 1024;
}

static std::atomic<int> g_heap0_windows {0};

HL_HEAPID
db_change_private_heap (cubthread::entry *, HL_HEAPID heap_id)
{
  if (heap_id == 0)
    {
      g_heap0_windows++;
    }
  return 0;
}

namespace cubthread
{
  entry &
  get_entry (void)
  {
    static entry *none = nullptr;
    return *none;		/* passed along to db_change_private_heap () only */
  }
}

/* mht's entry heap */
HL_HEAPID
db_create_fixed_heap (int, int)
{
  return (HL_HEAPID) 1;
}

void
db_destroy_fixed_heap (HL_HEAPID)
{
}

void *
db_fixed_alloc (HL_HEAPID, size_t size)
{
  return malloc (size);
}

void
db_fixed_free (HL_HEAPID, void *ptr)
{
  free (ptr);
}

SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };
static bool
boot_params ()
{
  prm_Def[PRM_ID_MAX_SUBQUERY_CACHE_SIZE].datatype = PRM_BIGINT;
  prm_Def[PRM_ID_MAX_SUBQUERY_CACHE_SIZE].value.v.bi = 2 * 1024 * 1024;
  prm_Def[PRM_ID_ER_LOG_DEBUG].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_ER_LOG_DEBUG].value.v.b = false;
  /* M6: pr_clear_value () of a key's copy reads it */
  prm_Def[PRM_ID_ORACLE_STYLE_EMPTY_STRING].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_ORACLE_STYLE_EMPTY_STRING].value.v.b = false;
  return true;
}
static const bool params_booted = boot_params ();

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 128 << 20, (size_t) 256 << 10, (size_t) 1 << 20, true, 0 };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
}

alignas (64) static unsigned char g_entry_bytes[sizeof (cubthread::entry)];

static cubthread::entry *
entry_p ()
{
  return reinterpret_cast<cubthread::entry *> (g_entry_bytes);
}

/* a match-only storage with no key column, as new_memoize_storage () leaves it (its grant aside) */
static memoize::storage *
make_storage (MEMCTX *parent)
{
  memoize::storage *s = (memoize::storage *) malloc (sizeof (memoize::storage));

  REQUIRE (s != nullptr);
  s = new (s) memoize::storage (entry_p (), (size_t) 2 * 1024 * 1024, 0, 0, nullptr, true);
  std::vector<DB_VALUE *> keys;
  s->init (keys);
  if (parent != nullptr)
    {
      s->attach_context (entry_p (), parent);
    }
  return s;
}

/* n distinct puts are one key here (no key column): put it, then look it up n times */
static void
fill (memoize::storage *s, int n)
{
  (void) s->begin_key ();
  REQUIRE (s->put () == memoize::result_code::SUCCESS);
  for (int i = 0; i < n; i++)
    {
      CHECK (s->has_key ());
      (void) s->key_hash ();
    }
}

static void
zero_node (XASL_NODE * node)
{
  memset ((void *) node, 0, sizeof (*node));
  node->type = SCAN_PROC;
}

static MEMCTX *
child_of (MEMCTX *parent, const char *name)
{
  for (MEMCTX *c = parent->first_child; c != nullptr; c = c->next_sibling)
    {
      if (strcmp (c->name, name) == 0)
	{
	  return c;
	}
    }
  return nullptr;
}

TEST_CASE ("M1 a storage's entries in its context, deleted with it", "[contract]")
{
  backend ();
  const int live = tl_state.live_contexts;
  const uint64_t refused = memctx_foreign_free_count ();
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;

  XASL_NODE node;
  zero_node (&node);
  node.memoize_storage = make_storage (&exec);
  MEMCTX *ctx = child_of (&exec, "memoize");
  REQUIRE (ctx != nullptr);
  CHECK (tl_state.live_contexts == live + 2);
  const int windows = g_heap0_windows;
  fill (node.memoize_storage, 50);
  CHECK (g_heap0_windows == windows);	/* no heap-0 window: the context is switched in */
  CHECK (memctx_mem_allocated (ctx, false) > 0);

  clear_memoize_storage (entry_p (), &node);
  CHECK (node.memoize_storage == nullptr);
  CHECK (child_of (&exec, "memoize") == nullptr);
  CHECK (tl_state.live_contexts == live + 1);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed == 0);

  memctx_delete (&exec);
  tl_state.query = nullptr;
  CHECK (tl_state.live_contexts == live);
  memctx_thread_trim (&tl_state);
}

TEST_CASE ("M2 the execution context goes first: the storage empties and forgets it", "[contract]")
{
  backend ();
  const int live = tl_state.live_contexts;
  const uint64_t refused = memctx_foreign_free_count ();
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;

  XASL_NODE node;
  zero_node (&node);
  node.memoize_storage = make_storage (&exec);
  fill (node.memoize_storage, 10);
  const size_t size = node.memoize_storage->get_current_size ();

  /* the execution ends without clearing the storage */
  memctx_delete (&exec);
  tl_state.query = nullptr;
  CHECK (tl_state.live_contexts == live);
  /* the trace's counts and size stay readable */
  CHECK (node.memoize_storage->get_current_size () == size);

  /* the clone's decache, on another thread */
  std::thread other ([&node] ()
  {
    clear_memoize_storage (entry_p (), &node);
  });
  other.join ();
  CHECK (node.memoize_storage == nullptr);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed == 0);
  memctx_thread_trim (&tl_state);
}

TEST_CASE ("M3 no execution context: no context, the allocators as before", "[contract]")
{
  backend ();
  const int live = tl_state.live_contexts;
  REQUIRE (tl_state.query == nullptr);
  XASL_NODE node;
  zero_node (&node);
  node.memoize_storage = make_storage (nullptr);
  CHECK (tl_state.live_contexts == live);
  const int windows = g_heap0_windows;
  fill (node.memoize_storage, 5);
  CHECK (g_heap0_windows > windows);	/* the heap-0 windows of before */
  clear_memoize_storage (entry_p (), &node);
  CHECK (node.memoize_storage == nullptr);
  CHECK (tl_state.live_contexts == live);
  CHECK (g_check_failed == 0);
}

TEST_CASE ("M4 the trace's size does not count the allocator's link", "[contract]")
{
  backend ();
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;
  memoize::storage *with = make_storage (&exec);
  memoize::storage *without = make_storage (nullptr);
  fill (with, 3);
  fill (without, 3);
  CHECK (with->get_current_size () == without->get_current_size ());

  XASL_NODE a, b;
  zero_node (&a);
  zero_node (&b);
  a.memoize_storage = with;
  b.memoize_storage = without;
  clear_memoize_storage (entry_p (), &a);
  clear_memoize_storage (entry_p (), &b);
  memctx_delete (&exec);
  tl_state.query = nullptr;
  memctx_thread_trim (&tl_state);
  CHECK (g_check_failed == 0);
}

/* memoize::storage's members as develop (d0cfb4d37, before CBRD-28848) declared them, in their order: the size the trace
 * showed there is m_key_sz + m_value_sz + m_hash_sz + bucket_count x sizeof (void *) + sizeof (this) */
struct develop_storage_layout
{
  size_t hit;
  size_t miss;
  struct timeval m_elapsed_time;
  const size_t m_max_storage_size;
  const int m_key_cnt;
  const int m_value_cnt;
  const bool m_match_only;
  memoize::value m_matched;
  THREAD_ENTRY *m_thread_p;
  VAL_LIST *m_val_list;
  memoize::fixed_allocator<memoize::key> m_key_fixed_allocator;
  size_t m_key_sz;
  size_t m_value_sz;
  size_t m_hash_sz;
  memoize::key *m_last_key;
  std::vector<DB_VALUE *> m_keyptr_src;
  std::unordered_multimap<memoize::key *, memoize::value *, memoize::key::hash, memoize::key::equal> m_key_value_map;
  std::vector<memoize::value *> m_current_value_list;
  bool disabled;
  bool insert_stopped;
  bool has_range;
  bool key_changed;
  bool current_key_joined;
  DB_VALUE *m_null_ends;
  bool m_null_ended;
  TSC_TICKS m_start_tick;
};

TEST_CASE ("M5 the trace's size of a storage is develop's formula", "[contract]")
{
  backend ();
  /* the table as the storage makes it (no bucket hint): its bucket count before any entry */
  std::unordered_multimap<memoize::key *, memoize::value *, memoize::key::hash, memoize::key::equal>
  probe (0, memoize::key::hash (), memoize::key::equal ());
  const size_t develop_size = sizeof (develop_storage_layout) + probe.bucket_count () * sizeof (void *);

  /* with no context, and with one: the grant, the trace flag and the context link are not the cache's */
  memoize::storage *plain = make_storage (nullptr);
  CHECK (plain->get_current_size () == develop_size);
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;
  memoize::storage *with = make_storage (&exec);
  CHECK (with->get_current_size () == develop_size);
  /* the storage object is larger than develop's by exactly those members */
  CHECK (sizeof (memoize::storage) > sizeof (develop_storage_layout));
  CHECK ((sizeof (memoize::storage) - sizeof (develop_storage_layout)) % sizeof (void *) == 0);

  XASL_NODE a, b;
  zero_node (&a);
  zero_node (&b);
  a.memoize_storage = plain;
  b.memoize_storage = with;
  clear_memoize_storage (entry_p (), &a);
  clear_memoize_storage (entry_p (), &b);
  memctx_delete (&exec);
  tl_state.query = nullptr;
  memctx_thread_trim (&tl_state);
  CHECK (g_check_failed == 0);
}

/* the subquery cache's own fields, as they were before the grant and the link (subquery_cache.h) */
struct sq_cache_own_fields
{
  SQ_KEY *sq_key_struct;
  MHT_TABLE *ht;
  UINT64 size_max;
  UINT64 size;
  bool enabled;
  struct
  {
    int hit;
    int miss;
  } stats;
};

static SQ_CACHE *
make_sq_node (XASL_NODE * node, SQ_KEY * key_struct)
{
  zero_node (node);
  SQ_CACHE *c = (SQ_CACHE *) calloc (1, sizeof (SQ_CACHE));
  REQUIRE (c != nullptr);
  memset (key_struct, 0, sizeof (*key_struct));
  c->sq_key_struct = key_struct;
  node->sq_cache = c;
  return c;
}

TEST_CASE ("C1 the subquery cache's size leaves the grant and the link out", "[contract]")
{
  backend ();
  XASL_NODE node;
  SQ_KEY key_struct;
  SQ_CACHE *c = make_sq_node (&node, &key_struct);
  REQUIRE (sq_cache_initialize (entry_p (), &node) == NO_ERROR);
  const UINT64 own = (UINT64) sizeof (sq_cache_own_fields);
  CHECK (own == 48);
  /* what sq_cache_initialize () adds after the structure: the table, its entries, the key struct, no key value */
  const int actual_entries = mht_calculate_htsize ((unsigned int) ((2 * 1024 * 1024) / SQ_CACHE_EXPECTED_ENTRY_SIZE));
  const UINT64 expected = own + sizeof (MHT_TABLE) + sizeof (HENTRY) * MAX (2, actual_entries / 2 + 1)
    + sizeof (HENTRY_PTR) * actual_entries + sizeof (SQ_KEY);
  CHECK (c->size == expected);
  sq_cache_destroy (entry_p (), c);
  memctx_thread_trim (&tl_state);
  free (c);
}

TEST_CASE ("C2 a subquery cache's context: deleted by its destroy, or forgotten when the execution goes first", "[contract]")
{
  backend ();
  const int live = tl_state.live_contexts;
  const uint64_t refused = memctx_foreign_free_count ();
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;

  /* the destroy deletes it */
  XASL_NODE node;
  SQ_KEY key_struct;
  SQ_CACHE *c = make_sq_node (&node, &key_struct);
  REQUIRE (sq_cache_initialize (entry_p (), &node) == NO_ERROR);
  REQUIRE (c->memctx_link.ctx != nullptr);
  CHECK (c->memctx_link.ctx->parent == &exec);
  CHECK (tl_state.live_contexts == live + 2);
  sq_cache_destroy (entry_p (), c);
  CHECK (c->memctx_link.ctx == nullptr);
  CHECK (tl_state.live_contexts == live + 1);

  /* the execution goes first */
  REQUIRE (sq_cache_initialize (entry_p (), &node) == NO_ERROR);
  REQUIRE (c->memctx_link.ctx != nullptr);
  memctx_delete (&exec);
  tl_state.query = nullptr;
  CHECK (c->memctx_link.ctx == nullptr);
  CHECK (tl_state.live_contexts == live);
  /* the grant is its thread's (phase 2): released there, then the clone's decache on another thread */
  memctx_grant_release (entry_p (), &c->mem_grant);
  std::thread other ([c] ()
  {
    sq_cache_destroy (entry_p (), c);
  });
  other.join ();
  CHECK (c->ht == nullptr);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed == 0);

  /* no execution: no context */
  REQUIRE (sq_cache_initialize (entry_p (), &node) == NO_ERROR);
  CHECK (c->memctx_link.ctx == nullptr);
  sq_cache_destroy (entry_p (), c);
  memctx_thread_trim (&tl_state);
  free (c);
}

#if defined (NDEBUG)
TEST_CASE ("M7 a storage cleared on another thread than its context's is destroyed by the context's thread", "[contract]")
{
  backend ();
  const int live = tl_state.live_contexts;
  const uint64_t refused = memctx_foreign_free_count ();
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;

  XASL_NODE node;
  zero_node (&node);
  node.memoize_storage = make_storage (&exec);
  fill (node.memoize_storage, 10);
  REQUIRE (child_of (&exec, "memoize") != nullptr);

  /* against the contract: another thread clears the storage while its context lives on this one */
  const int windows = g_heap0_windows;
  std::thread other ([&node] ()
  {
    clear_memoize_storage (entry_p (), &node);
  });
  other.join ();
  CHECK (node.memoize_storage == nullptr);	/* the node forgets it, as before */
  CHECK (child_of (&exec, "memoize") != nullptr);	/* the other thread deleted no context of this one */
  CHECK (g_heap0_windows == windows);	/* and did not run the storage's destructor (its heap-0 window) */
  CHECK (tl_state.live_contexts == live + 2);

  /* the context's thread: the delete of the execution context empties the storage and destroys it */
  memctx_delete (&exec);
  tl_state.query = nullptr;
  CHECK (g_heap0_windows > windows);	/* the destructor ran, here (its window and the way back are both counted);
					 * before the fix: never (a leak) */
  CHECK (tl_state.live_contexts == live);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed == 0);
  memctx_thread_trim (&tl_state);
}
#endif /* NDEBUG */

TEST_CASE ("M6 a storage whose context ran out frees each entry where it came from", "[contract]")
{
  backend ();
  const int live = tl_state.live_contexts;
  const uint64_t refused = memctx_foreign_free_count ();
  MEMCTX exec;
  REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;

  /* one INTEGER key column (the outer value) and one INTEGER value column (the inner row) */
  DB_VALUE key_src, val_slot;
  db_make_int (&key_src, 0);
  db_make_int (&val_slot, 0);
  qproc_db_value_list val_node;
  memset (&val_node, 0, sizeof (val_node));
  val_node.val = &val_slot;
  VAL_LIST val_list;
  memset (&val_list, 0, sizeof (val_list));
  val_list.valp = &val_node;
  val_list.val_cnt = 1;

  memoize::storage *s = (memoize::storage *) malloc (sizeof (memoize::storage));
  REQUIRE (s != nullptr);
  s = new (s) memoize::storage (entry_p (), (size_t) 2 * 1024 * 1024, 1, 1, &val_list, false);
  std::vector<DB_VALUE *> keys { &key_src };
  s->init (keys);
  s->attach_context (entry_p (), &exec);
  MEMCTX *ctx = child_of (&exec, "memoize");
  REQUIRE (ctx != nullptr);
  XASL_NODE node;
  zero_node (&node);
  node.memoize_storage = s;

  auto put_key = [&] (int k)
  {
    db_make_int (&key_src, k);
    db_make_int (&val_slot, k * 10);
    (void) s->begin_key ();
    return s->put ();
  };
  auto get_key = [&] (int k)
  {
    db_make_int (&key_src, k);
    db_make_int (&val_slot, -1);
    s->set_key_changed ();
    const memoize::result_code rc = s->get ();
    return (rc == memoize::result_code::SUCCESS) ? db_get_int (&val_slot) : -1;
  };

  /* the first half: from the context */
  const int N = 20;
  for (int k = 0; k < N; k++)
    {
      REQUIRE (put_key (k) == memoize::result_code::SUCCESS);
    }
  const size_t ctx_bytes = memctx_mem_allocated (ctx, false);
  CHECK (ctx_bytes > 0);

  /* the range runs out, and the storage's context is filled to its last byte: its next request is refused */
  MEMCTX *hog = memctx_create (nullptr, "hog", MEMCTX_GENERAL, nullptr);
  REQUIRE (hog != nullptr);
  for (int n = 0; memctx_alloc (hog, (size_t) 32 << 10) != nullptr; n++)
    {
      REQUIRE (n < 100000);
    }
  for (size_t size = 4096; size >= 16; size /= 2)
    {
      while (memctx_alloc (ctx, size) != nullptr)
	{
	}
    }
  REQUIRE (memctx_alloc (ctx, sizeof (memoize::key)) == nullptr);
  const size_t ctx_full = memctx_mem_allocated (ctx, false);

  /* the second half: the context refuses, the fixed allocator and malloc take over */
  for (int k = N; k < 2 * N; k++)
    {
      REQUIRE (put_key (k) == memoize::result_code::SUCCESS);
    }
  CHECK (memctx_mem_allocated (ctx, false) == ctx_full);	/* nothing more came from the context */

  /* every entry answers, whichever origin */
  for (int k = 0; k < 2 * N; k++)
    {
      CHECK (get_key (k) == k * 10);
    }

  clear_memoize_storage (entry_p (), &node);
  CHECK (node.memoize_storage == nullptr);
  CHECK (child_of (&exec, "memoize") == nullptr);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed == 0);

  memctx_delete (hog);
  memctx_delete (&exec);
  tl_state.query = nullptr;
  CHECK (tl_state.live_contexts == live);
  memctx_thread_trim (&tl_state);
}
