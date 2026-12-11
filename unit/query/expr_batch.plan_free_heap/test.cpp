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
 *
 * Real code: expr_batch.c (unit under test), memory_context.c, memory_alloc.c (SA db_private_*).  Faked: the lea heap
 * (hl_lea_alloc/realloc/free over malloc, counting live blocks -- what the test checks), db_is_utility_thread ()
 * (false), db_on_server (1).  Contexts: range 64 MiB, thread cache 256 KiB, memctx_bypass_size 64 KiB (the
 * parameter's minimum), so small arrays cross it.
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "memory_alloc.h"
#include "memory_context.h"
#include "error_code.h"

#include <cstdlib>
#include <cstring>
#include <set>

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

/* ---- hooks (hooks.cpp, appended to expr_batch.c) ---- */
void *unitseam_plan_new (MEMCTX * query);
int unitseam_plan_fill (void *plan, int n_vecs, size_t bytes);
void unitseam_plan_count (void *plan, int *heap, int *ctx);
void unitseam_plan_free (void *plan);

static const size_t BYPASS = (size_t) 64 << 10;

static void
setup ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 64 << 20, (size_t) 256 << 10, BYPASS };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_Bypass_size == BYPASS);
  private_heap_id = 1;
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
