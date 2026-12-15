/*
 * CBRD-28848 phase 2 defect (CTP sql debug, cubridsus-1502): a parallel aptr job's memoize grant released on the
 * main thread.  qexec_clear_xasl_for_parallel_aptr () -- the worker's clear of the block its job ran -- leaves the
 * block's memoize storages to the main thread's qexec_clear_xasl () (their trace counts are read there), which
 * releases the storage's grant: the reservation the worker made on its own thread comes off the main thread's sum,
 * and the outermost execution's debug check (query_executor.c `memctx_ts->reserved == memctx_reserved_before`) fails
 * with the main thread at -816 and the worker at +816 per execution.
 *
 * Since the grants count from the moment they are taken (engine ab1291e0b, memctx_grant_charge ()), what a thread
 * holds for a storage's grant is the grant's ceiling -- 2 MiB here -- with the 816 bytes the storage reserves counted
 * inside it, not the 816 bytes alone.  The contract of the cases is unchanged: whatever the worker's grant holds
 * goes back on the worker.
 *
 *   A1 [contract] a job's block on a worker (the storage made, its grant taken and 816 bytes reserved on it, on the
 *      worker); the worker's
 *      qexec_clear_xasl_for_parallel_aptr (); the main thread's clear_memoize_storage () (as qexec_clear_xasl () does
 *      first): both threads' reservation sums back to 0, the counter plus both deltas back to its start, the storage
 *      gone, no debug check failed
 *   A2 [contract] the job on the main thread itself (is_on_root_thread): the same clears on one thread balance
 *   A3 [contract] (PR#9229 review, G11-01) a block with an executor of its own that the job's worker ran inline -- the
 *      job's block has one aptr only, so it has no executor and runs that aptr itself; the aptr has two aptrs of its
 *      own and so an executor -- ended as XASL_SUCCESS: the worker's clear of the job goes into it (nobody else
 *      clears what the worker allocated under it), and the grant its scan took goes back on the worker.  Before the
 *      fix the clear skipped every aptr with an executor: the worker kept +816 and the main thread released -816.
 *   A4 [contract] a block with an executor still in its initial status (cleared by the thread that ran it as a job,
 *      not run, or running elsewhere) is left alone as before: a grant another thread holds under it is not touched
 *      by this thread's clear, and no check fails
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
#include <chrono>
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

static const int64_t STORAGE_BYTES = 816;	/* what the storage keeps outside contexts (the core's threads held it:
						 * -816 on main, +816 per job on the worker, as a grant counted then) */
static const int64_t GRANT_BYTES = 2 * 1024 * 1024;	/* the grant: memoize_memory_limit */

/* what a grant holds in the server's work memory (memctx_grant_charge ()): its ceiling less what its contexts' blocks
 * count, or what it keeps outside contexts once that is more */
static int64_t
charge_of (const MEMCTX_GRANT & g)
{
  const int64_t ahead = (g.bytes > g.in_context) ? (int64_t) (g.bytes - g.in_context) : 0;

  return (ahead > g.reserved) ? ahead : g.reserved;
}

/* a zeroed thread entry: the clears pass it along; the faked memctx_get_thread_state () ignores it */
alignas (64) static unsigned char g_entry_bytes[2][sizeof (cubthread::entry)];

static cubthread::entry *
entry_of (int i)
{
  return reinterpret_cast<cubthread::entry *> (g_entry_bytes[i]);
}

/* what new_memoize_storage () leaves on the thread that runs the scan: a storage, its grant, its size reserved -- the
 * thread holds the grant's charge, which is its ceiling: the storage's size is counted inside it */
static memoize::storage *
make_storage (cubthread::entry *thread_p)
{
  memoize::storage *s = (memoize::storage *) malloc (sizeof (memoize::storage));

  REQUIRE (s != nullptr);
  s = new (s) memoize::storage (thread_p, (size_t) 2 * 1024 * 1024, 0, 0, nullptr, true);
  REQUIRE (memctx_grant_acquire (thread_p, &s->mem_grant, GRANT_BYTES, 0) == (uint64_t) GRANT_BYTES);
  REQUIRE (tl_state.reserved == GRANT_BYTES);	/* counted when it is taken */
  memctx_grant_reserve (thread_p, &s->mem_grant, STORAGE_BYTES);
  REQUIRE (s->mem_grant.reserved == STORAGE_BYTES);
  REQUIRE (tl_state.reserved == charge_of (s->mem_grant));
  REQUIRE (tl_state.reserved == GRANT_BYTES);	/* inside the ceiling, not on top of it */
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

  CHECK (worker_reserved == 0);	/* before the fix: the worker kept the grant's charge */
  CHECK (tl_state.reserved == 0);	/* before the fix: minus that, the main thread's outermost check fails */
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

/* an executor's address for a node: the partial clear only tests the pointer */
static parallel_query_execute::query_executor *
some_executor ()
{
  return reinterpret_cast<parallel_query_execute::query_executor *> ((uintptr_t) 0x1000);
}

TEST_CASE ("A3 a block with an executor the worker ran inline is cleared by the worker", "[contract]")
{
  memset (g_entry_bytes, 0, sizeof (g_entry_bytes));
  memctx_thread_trim (&tl_state);
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int checks0 = g_check_failed.load ();
  XASL_NODE job, inner;
  int64_t worker_reserved = -1, worker_delta = -1;
  bool held_after_worker = true;

  zero_node (&job);
  zero_node (&inner);
  job.aptr_list = &inner;
  inner.px_executor = some_executor ();
  /* the job's worker: runs the job's block, and the block's only aptr inline (qexec_execute_mainblock () ends it as
   * XASL_SUCCESS); the aptr's scan makes the storage.  Then the worker clears the job. */
  std::thread worker ([&] ()
  {
    inner.memoize_storage = make_storage (entry_of (1));
    inner.status = XASL_SUCCESS;
    (void) qexec_clear_xasl_for_parallel_aptr (entry_of (1), &job, true);
    held_after_worker = inner.memoize_storage != nullptr && inner.memoize_storage->mem_grant.held;
    worker_reserved = tl_state.reserved;
    worker_delta = tl_state.delta_reserved;
    memctx_thread_trim (&tl_state);
  });
  worker.join ();
  REQUIRE (inner.memoize_storage != nullptr);	/* the storage stays for the main thread's trace, as the job's own */
  CHECK (!held_after_worker);	/* before the fix: still held, the main thread's to release */
  CHECK (IS_XASL_INITIAL_STATUS (inner.status));	/* cleared: a second clear of the job skips it */

  clear_memoize_storage (entry_of (0), &inner);
  CHECK (inner.memoize_storage == nullptr);
  CHECK (worker_reserved == 0);	/* before the fix: plus the grant's charge */
  CHECK (tl_state.reserved == 0);	/* before the fix: minus it */
  CHECK (worker_delta + tl_state.delta_reserved == 0);
  memctx_thread_trim (&tl_state);
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  CHECK (g_check_failed.load () == checks0);
  tl_state.reserved = 0;
}

TEST_CASE ("A4 a block with an executor in its initial status is left to the thread that runs it", "[contract]")
{
  memset (g_entry_bytes, 0, sizeof (g_entry_bytes));
  memctx_thread_trim (&tl_state);
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int checks0 = g_check_failed.load ();
  XASL_NODE job, inner;
  std::atomic<int> step {0};
  int64_t other_reserved = -1;

  zero_node (&job);
  zero_node (&inner);
  job.aptr_list = &inner;
  inner.px_executor = some_executor ();
  inner.status = XASL_INITIALIZED;
  /* another thread runs the block as a job of its own: its scan took the grant, the job has not ended */
  std::thread other ([&] ()
  {
    inner.memoize_storage = make_storage (entry_of (1));
    step = 1;
    while (step.load () != 2)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (1));
      }
    /* its own clear, at the job's end */
    (void) qexec_clear_xasl_for_parallel_aptr (entry_of (1), &inner, true);
    other_reserved = tl_state.reserved;
    memctx_thread_trim (&tl_state);
  });
  while (step.load () != 1)
    {
      std::this_thread::sleep_for (std::chrono::milliseconds (1));
    }
  /* this thread clears the block that holds it (an error here ended the parent early) */
  (void) qexec_clear_xasl_for_parallel_aptr (entry_of (0), &job, true);
  CHECK (inner.memoize_storage != nullptr);
  CHECK (inner.memoize_storage->mem_grant.held);	/* the other thread's, untouched */
  CHECK (tl_state.reserved == 0);
  CHECK (g_check_failed.load () == checks0);
  step = 2;
  other.join ();
  CHECK (other_reserved == 0);

  clear_memoize_storage (entry_of (0), &inner);
  CHECK (inner.memoize_storage == nullptr);
  CHECK (tl_state.reserved == 0);
  memctx_thread_trim (&tl_state);
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  CHECK (g_check_failed.load () == checks0);
  tl_state.reserved = 0;
}
