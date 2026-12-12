/*
 * CBRD-28848 phase 2 defect (CTP sql debug, cubridsus-1502): a parallel aptr job's memoize grant released on the
 * main thread.  qexec_clear_xasl_for_parallel_aptr () -- the worker's clear of the block its job ran -- leaves the
 * block's memoize storages to the main thread's qexec_clear_xasl () (their trace counts are read there), which
 * releases the storage's grant: the reservation the worker made on its own thread comes off the main thread's sum,
 * and the outermost execution's debug check (query_executor.c `memctx_ts->reserved == memctx_reserved_before`) fails
 * with the main thread at -816 and the worker at +816 per execution.
 *
 *   A1 [contract] a job's block on a worker (the storage made, reserved 816 bytes, on the worker); the worker's
 *      qexec_clear_xasl_for_parallel_aptr (); the main thread's clear_memoize_storage () (as qexec_clear_xasl () does
 *      first): both threads' reservation sums back to 0, the counter plus both deltas back to its start, the storage
 *      gone, no debug check failed
 *   A2 [contract] the job on the main thread itself (is_on_root_thread): the same clears on one thread balance
 *
 * Real code: memory_context.c (TU), query_executor.c (extra: qexec_clear_xasl_for_parallel_aptr ()), memoize.cpp
 * (extra: memoize::storage, clear_memoize_storage (), release_memoize_grant () where it exists).  Faked:
 * memctx_get_thread_state () (thread_local), memctx_check_failed () (counts), memctx_debug_log_bypass () (no log),
 * memctx_server_work_mem_limit () (64 GiB: no pressure), and what the clears reach outside these TUs:
 * xcache_uses_clones (), hjoin_rtf_free_list (), hjoin_px_exchange_destroy (), db_change_private_heap (),
 * cubthread::get_entry ().  The XASL node is zeroed but its type and its storage, so its clear touches no list,
 * spec or predicate.
 */
#include "catch.hpp"

#include "memory_context.h"
#include "memoize.hpp"
#include "query_executor.h"
#include "thread_entry.hpp"
#include "xasl.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>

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

/* what the clears reach outside the three real TUs (the zeroed node gives them nothing to do) */
bool
xcache_uses_clones (void)
{
  return false;
}

void
hjoin_rtf_free_list (cubthread::entry *, xasl_node *)
{
}

void
hjoin_px_exchange_destroy (cubthread::entry *, xasl_node *)
{
}

HL_HEAPID
db_change_private_heap (cubthread::entry *, HL_HEAPID)
{
  return 0;
}

namespace cubthread
{
  entry &
  get_entry (void)
  {
    static entry *none = nullptr;
    return *none;		/* the storage's destructor passes it along to db_change_private_heap () only */
  }
}

/* ---- hooks (hooks.cpp) ---- */
INT64 memctx_hook_server_reserved_raw (void);

static const int64_t STORAGE_BYTES = 816;	/* what the core's threads held: -816 on main, +816 per job on the worker */

/* a zeroed thread entry: the clears pass it along; the faked memctx_get_thread_state () ignores it */
alignas (64) static unsigned char g_entry_bytes[2][sizeof (cubthread::entry)];

static cubthread::entry *
entry_of (int i)
{
  return reinterpret_cast<cubthread::entry *> (g_entry_bytes[i]);
}

/* what new_memoize_storage () leaves on the thread that runs the scan: a storage, its grant, its size reserved */
static memoize::storage *
make_storage (cubthread::entry *thread_p)
{
  memoize::storage *s = (memoize::storage *) malloc (sizeof (memoize::storage));

  REQUIRE (s != nullptr);
  s = new (s) memoize::storage (thread_p, (size_t) 2 * 1024 * 1024, 0, 0, nullptr, true);
  REQUIRE (memctx_grant_acquire (thread_p, &s->mem_grant, 2 * 1024 * 1024, 0) == 2 * 1024 * 1024);
  memctx_grant_reserve (thread_p, &s->mem_grant, STORAGE_BYTES);
  REQUIRE (tl_state.reserved == STORAGE_BYTES);
  return s;
}

static void
zero_node (XASL_NODE * node)
{
  memset ((void *) node, 0, sizeof (*node));
  node->type = SCAN_PROC;
}

TEST_CASE ("A1 a parallel aptr job's memoize grant goes back on its worker", "[contract]")
{
  memset (g_entry_bytes, 0, sizeof (g_entry_bytes));
  memctx_thread_trim (&tl_state);
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int checks0 = g_check_failed.load ();
  XASL_NODE node;
  int64_t worker_reserved = -1, worker_delta = -1;

  zero_node (&node);
  /* the job's worker: runs the block (its scan makes the storage), then clears the block for the parallel aptr */
  std::thread worker ([&] ()
  {
    node.memoize_storage = make_storage (entry_of (1));
    (void) qexec_clear_xasl_for_parallel_aptr (entry_of (1), &node, true);
    worker_reserved = tl_state.reserved;
    worker_delta = tl_state.delta_reserved;
    memctx_thread_trim (&tl_state);	/* a pool thread's later trim: its delta goes to the counter */
  });
  worker.join ();
  /* the storage stays for the main thread (its trace counts), as before the grants existed */
  REQUIRE (node.memoize_storage != nullptr);

  /* the main thread's qexec_clear_xasl () of the query clears the storage */
  clear_memoize_storage (entry_of (0), &node);
  CHECK (node.memoize_storage == nullptr);

  CHECK (worker_reserved == 0);	/* before the fix: +816, the worker kept it */
  CHECK (tl_state.reserved == 0);	/* before the fix: -816, the main thread's outermost check fails */
  CHECK (worker_delta + tl_state.delta_reserved == 0);
  memctx_thread_trim (&tl_state);
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  CHECK (g_check_failed.load () == checks0);
  tl_state.reserved = 0;	/* whatever happened, the next case starts clean */
}

TEST_CASE ("A2 the job on the main thread balances on it", "[contract]")
{
  memctx_thread_trim (&tl_state);
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int checks0 = g_check_failed.load ();
  XASL_NODE node;

  zero_node (&node);
  node.memoize_storage = make_storage (entry_of (0));
  (void) qexec_clear_xasl_for_parallel_aptr (entry_of (0), &node, true);
  REQUIRE (node.memoize_storage != nullptr);
  clear_memoize_storage (entry_of (0), &node);
  CHECK (node.memoize_storage == nullptr);
  CHECK (tl_state.reserved == 0);
  memctx_thread_trim (&tl_state);
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  CHECK (g_check_failed.load () == checks0);
}
