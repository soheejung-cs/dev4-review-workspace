/*
 * CBRD-28848 phase 1 -- a page batch plan built under a context frees the arrays its context does not own
 * (src/query/expr_batch.c expr_batch_plan_free, SA_MODE; found by the TLA+ model tla/base/memctx, MemCtxLifetime
 * lifetime_plan_leak, D2).
 *
 * A plan's arrays come from its context, except an array above memctx_bypass_size: eb_plan_alloc () gives it the
 * private heap, and eb_grow ()'s db_private_realloc () moves a context array there once it grows past the threshold.
 * expr_batch_plan_free () used to free only another thread's representation arrays before deleting the context; the
 * rest stayed on the private heap (release: until the request's heap clear; debug: the request's leak check).
 *
 *   P1  [contract] a plan whose vecs grew past the threshold and whose other arrays were asked above it: every array
 *       not the context's goes back to the private heap at the plan's free, the context's ones go with the context,
 *       nothing is freed twice
 *   P2  [contract] a plan whose arrays all fit the context: its free touches the private heap not at all
 *   P3  [contract] (PR#9229 review, G5-01 / G6-01) the address range runs out while the plan is built: its context
 *       refuses, eb_plan_alloc () and eb_grow () take the arrays from the thread's current context (the request
 *       context's stand-in) -- chunks of a context, but not of the plan's.  The plan's free gives every one of them
 *       back to that context: the next requests of the same size get those very chunks.  (Before the fix the free
 *       skipped every pointer of any context, so they stayed until the request's end, and a server debug build's
 *       request leak check stopped the server.)
 *   P4  [contract] (PR#9229 review comment 4924474666, G5-03) a line of the arena asked when its context has no block
 *       left comes from the obstack, as a line above memctx_bypass_size does, instead of failing the batch; the
 *       plan's free destroys the obstack
 *
 * Real code: expr_batch.c (unit under test), memory_context.c, memory_alloc.c (SA db_private_*).  Faked: the lea heap
 * (hl_lea_alloc/realloc/free over malloc, counting live blocks -- what the test checks), the obstack heap
 * (hl_register_ostk_heap/hl_ostk_alloc/hl_unregister_ostk_heap over malloc, counting live heaps), er_set () (counts),
 * db_is_utility_thread () (false), db_on_server (1).  Contexts: range 64 MiB, thread cache 256 KiB,
 * memctx_bypass_size 64 KiB (the parameter's minimum), so small arrays cross it.
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "memory_alloc.h"
#include "memory_context.h"
#include "error_code.h"

#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <vector>

/* ---- fakes ---- */
bool
db_is_utility_thread ()
{
  return false;
}

unsigned int db_on_server = 1;

static std::set<void *> g_live;	/* blocks of the private heap not freed yet */
static int g_bad_free = 0;

void *
hl_lea_alloc (UINTPTR, size_t sz)
{
  void *p = malloc (sz);
  if (p != nullptr)
    {
      g_live.insert (p);
    }
  return p;
}

void *
hl_lea_realloc (UINTPTR, void *ptr, size_t sz)
{
  if (ptr != nullptr && g_live.erase (ptr) == 0)
    {
      g_bad_free++;
    }
  void *p = realloc (ptr, sz);
  if (p != nullptr)
    {
      g_live.insert (p);
    }
  return p;
}

void
hl_lea_free (UINTPTR, void *ptr)
{
  if (ptr == nullptr)
    {
      return;
    }
  if (g_live.erase (ptr) == 0)
    {
      g_bad_free++;
      return;
    }
  free (ptr);
}

/* the obstack heap: every line a malloc, freed when its heap is unregistered */
static std::map<UINTPTR, std::vector<void *>> g_ostk;
static UINTPTR g_ostk_next = 100;

UINTPTR
hl_register_ostk_heap (int)
{
  g_ostk[++g_ostk_next];
  return g_ostk_next;
}

void *
hl_ostk_alloc (UINTPTR heap_id, size_t sz)
{
  auto it = g_ostk.find (heap_id);
  if (it == g_ostk.end ())
    {
      return nullptr;
    }
  void *p = malloc (sz);
  it->second.push_back (p);
  return p;
}

void
hl_unregister_ostk_heap (UINTPTR heap_id)
{
  auto it = g_ostk.find (heap_id);
  if (it == g_ostk.end ())
    {
      return;
    }
  for (void *p : it->second)
    {
      free (p);
    }
  g_ostk.erase (it);
}

static int g_er_set = 0;

extern "C" void
er_set (int, const char *, const int, int, int, ...)
{
  g_er_set++;
}

/* ---- hooks (hooks.cpp, appended to expr_batch.c) ---- */
void *unitseam_plan_new (MEMCTX * query);
int unitseam_plan_fill (void *plan, int n_vecs, size_t bytes);
void unitseam_plan_count (void *plan, int *heap, int *ctx);
void unitseam_plan_free (void *plan);
bool unitseam_plan_ctx_fill (void *plan);
int unitseam_plan_arrays (void *plan, void **out, int max);
void *unitseam_plan_arena_line (void *plan, size_t bytes, bool *from_obstack, bool *has_arena_ctx);

static const size_t BYPASS = (size_t) 64 << 10;

static void
setup ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 64 << 20, (size_t) 256 << 10, BYPASS };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_Bypass_size == BYPASS);
  private_heap_id = 1;
  /* A slot keeps the kind that took it first (memctx_global_get ()): P3 and P4 use the whole range up with GENERAL
   * runs, after which a row context gets a block only from a run that was a row context's before.  Three such runs
   * are made here, once, for P4's arena. */
  static bool row_runs = false;
  if (!row_runs)
    {
      MEMCTX *row = memctx_create (nullptr, "row_runs", MEMCTX_ROW, nullptr);
      REQUIRE (row != nullptr);
      for (int i = 0; i < 3; i++)
	{
	  REQUIRE (memctx_alloc (row, (size_t) 48 << 10) != nullptr);
	}
      memctx_delete (row);
      memctx_thread_trim (&memctx_Sa_thread);
      row_runs = true;
    }
}

TEST_CASE ("P1 arrays above the threshold go back to the private heap at the plan's free", "[contract]")
{
  setup ();
  MEMCTX *exec = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (exec != nullptr);
  const size_t live0 = g_live.size ();
  void *plan = unitseam_plan_new (exec);
  REQUIRE (plan != nullptr);
  /* vecs: 4096 elements grown from the context past 64 KiB; the others asked at 100 KiB */
  REQUIRE (unitseam_plan_fill (plan, 4096, (size_t) 100 << 10) == 0);
  int heap = 0, ctx = 0;
  unitseam_plan_count (plan, &heap, &ctx);
  CHECK (heap == 15);		/* vecs (moved) and the 14 arrays asked above the threshold */
  CHECK (ctx == 2);		/* the second representation's small arrays */
  CHECK (g_live.size () == live0 + 15);

  unitseam_plan_free (plan);
  CHECK (g_live.size () == live0);	/* nothing left on the private heap */
  CHECK (g_bad_free == 0);
  memctx_delete (exec);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}

TEST_CASE ("P2 a plan within the context leaves the private heap alone", "[contract]")
{
  setup ();
  MEMCTX *exec = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (exec != nullptr);
  const size_t live0 = g_live.size ();
  void *plan = unitseam_plan_new (exec);
  REQUIRE (plan != nullptr);
  REQUIRE (unitseam_plan_fill (plan, 64, 1024) == 0);
  int heap = 0, ctx = 0;
  unitseam_plan_count (plan, &heap, &ctx);
  CHECK (heap == 0);
  CHECK (ctx == 17);
  CHECK (g_live.size () == live0);
  unitseam_plan_free (plan);
  CHECK (g_live.size () == live0);
  CHECK (g_bad_free == 0);
  memctx_delete (exec);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
}

/* every run of the range into one context: 32 KiB chunks (a run each) until none is left, the thread's cache
 * included.  The caller deletes the context to give the range back. */
static MEMCTX *
use_up_range ()
{
  MEMCTX *hog = memctx_create (nullptr, "hog", MEMCTX_GENERAL, nullptr);
  REQUIRE (hog != nullptr);
  int n = 0;
  while (memctx_alloc (hog, (size_t) 32 << 10) != nullptr)
    {
      n++;
      REQUIRE (n < 100000);
    }
  /* and no run for a new context either */
  REQUIRE (memctx_create (nullptr, "none", MEMCTX_GENERAL, nullptr) == nullptr);
  return hog;
}

TEST_CASE ("P3 arrays the plan's context refused go back to the context that gave them", "[contract]")
{
  setup ();
  MEMCTX *exec = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (exec != nullptr);
  /* the request context's stand-in: what db_private_alloc () takes from outside a window; it has its block before
   * the range runs out */
  MEMCTX *base = memctx_create (nullptr, "request", MEMCTX_GENERAL, nullptr);
  REQUIRE (base != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, base);
  const size_t live0 = g_live.size ();
  void *plan = unitseam_plan_new (exec);
  REQUIRE (plan != nullptr);

  MEMCTX *hog = use_up_range ();
  REQUIRE (unitseam_plan_ctx_fill (plan));	/* the plan's context: full, and no block to come */

  const size_t BYTES = 1024;
  REQUIRE (unitseam_plan_fill (plan, 64, BYTES) == 0);
  int heap = 0, ctx = 0;
  unitseam_plan_count (plan, &heap, &ctx);
  CHECK (heap == 0);		/* the request context had room: nothing reached the private heap */
  CHECK (ctx == 17);		/* chunks of a context every one -- the request context's, not the plan's (it is full) */
  CHECK (g_live.size () == live0);
  void *arr[32];
  const int n_arr = unitseam_plan_arrays (plan, arr, 32);
  REQUIRE (n_arr == 17);
  std::set<void *> held (arr, arr + n_arr);

  unitseam_plan_free (plan);

  /* 14 arrays were asked at BYTES (all but vecs and the second representation's): the request context has them
   * back, so its next 14 requests of that size are those chunks; a chunk never freed would not come again */
  int reused = 0;
  for (int i = 0; i < 14; i++)
    {
      void *p = db_private_alloc (nullptr, BYTES);
      REQUIRE (p != nullptr);
      if (held.count (p) != 0)
	{
	  reused++;
	}
    }
  CHECK (reused == 14);
  CHECK (g_live.size () == live0);
  CHECK (g_bad_free == 0);

  (void) memctx_thread_switch (&memctx_Sa_thread, saved);
  memctx_delete (hog);
  memctx_delete (base);
  memctx_delete (exec);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}

TEST_CASE ("P4 a line the arena's context has no block for comes from the obstack", "[contract]")
{
  setup ();
  MEMCTX *exec = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (exec != nullptr);
  void *plan = unitseam_plan_new (exec);
  REQUIRE (plan != nullptr);
  const size_t heaps0 = g_ostk.size ();
  const int er0 = g_er_set;
  bool from_obstack = false, has_arena_ctx = false;

  /* the first line makes the arena's context and comes from it */
  void *line0 = unitseam_plan_arena_line (plan, 256, &from_obstack, &has_arena_ctx);
  REQUIRE (line0 != nullptr);
  REQUIRE (has_arena_ctx);
  CHECK (!from_obstack);
  CHECK (memctx_owns_ptr (line0));

  MEMCTX *hog = use_up_range ();
  /* lines until the arena's block is used up: the next one needs a block the range does not have */
  void *line = nullptr;
  int n = 0;
  do
    {
      line = unitseam_plan_arena_line (plan, 4096, &from_obstack, &has_arena_ctx);
      n++;
    }
  while (line != nullptr && !from_obstack && n < 1000);
  CHECK (line != nullptr);	/* before the fix: NULL and an error, the batch declined */
  CHECK (from_obstack);
  CHECK ((line == nullptr || !memctx_owns_ptr (line)));
  CHECK (((uintptr_t) line & 63) == 0);
  CHECK (g_er_set == er0);
  CHECK (g_ostk.size () == heaps0 + (from_obstack ? 1 : 0));

  unitseam_plan_free (plan);
  CHECK (g_ostk.size () == heaps0);	/* the obstack went with the plan */
  memctx_delete (hog);
  memctx_delete (exec);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}
