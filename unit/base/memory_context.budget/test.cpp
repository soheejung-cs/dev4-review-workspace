/*
 * CBRD-28848 phase 2 -- work memory: large chunks, grants, reservations and budgets (src/base/memory_context.c,
 * server mode).
 *
 * The contract of the shared state (the comment at memctx_Server_reserved): I1 the server counter plus every thread's
 * delta equals the reservations alive, and each goes back exactly once on every exit; I2 a grant lies in
 * [floor, ceiling]; I3 a context's memory is touched by its own thread only.
 *
 *   G1 [contract] memctx_grant_compute: S <= L/2 (0, L/4, L/2) and no budget: the ceiling exactly
 *   G2 [contract] L/2 < S < L: ceiling x (L - S) / (L/2), at least ceiling / 16 (3L/4 -> 1/2, L - 1 -> 1/16)
 *   G3 [contract] S >= L (L, 2L): the floor
 *   G4 [contract] floor and ceiling: a floor above the ceiling is the ceiling; never below floor nor above ceiling
 *   G5 [contract] query budget Q: min with Q - granted, the floor once used up; Q 0 is no limit
 *   G6 [contract] L 0 is no safety net; 200,000 random inputs: floor' <= g <= ceiling, g non-increasing in S and in
 *       the query's granted sum
 *   B1 [contract] acquire/release with no budget: held at the ceiling; release zeroes the grant; a second release
 *       does nothing; an acquire on a held grant releases it first
 *   B2 [contract] budget: grants sum in it, shrink gives the rest back, release takes a grant out, a nested budget
 *       gets at most its parent's remainder (1, not 0, when nothing is left); D: a grant alive at the end is reported
  *   B3 [contract] a grant counts from the moment it is taken (review r4924474625): the server counter moves by the
 *       grant at the acquire, with no trim; what the operator reserves within its grant moves nothing; what it
 *       reserves past it moves the thread's sum by the excess only -- a delta under 1 MiB stays with the thread
 *       until the trim, one of 1 MiB reaches the server counter at once; release brings everything back
 *   B4 [contract] exits: the normal end, an error path's clear followed by the final clear, a restart without a
 *       clear, an interrupt between reserve and clear -- each grant's reservation and budget share go back exactly
 *       once (the thread's sum and the budget back to their start)
 *   B5 [contract] a stale budget pointer (the same object begun again, a new serial) is never matched; an outer
 *       grant released while a nested execution runs finds the outer budget
  *   B6 [contract] pressure: a grant held past L/2 makes the next grant what memctx_grant_compute gives for that S
 *       (smaller than the ceiling, at least ceiling / 16); its release gives the ceiling back
 *   B7 [contract] two threads: a grant taken on one and released on the other keeps I1 (the counter plus both
 *       deltas is back at its start, and so is the counter after both trims); the releasing thread finds no budget
 *       of the other's
 *   B8 [contract] (debug build) a reservation or a release made on a thread that did not acquire the grant, and a
 *       thread releasing more than it reserved, are each reported at the call (bb0cd0369)
  *   B9 [contract] operators that start together cannot all take their ceilings (review r4924474625): 32 grants of
 *       8 MiB taken in a row with L = 64 MiB, nothing reserved by any of them, sum to at most L + one ceiling, the
 *       later ones are smaller, the last ones 0; the same from 8 threads at once (the grant is decided and counted
 *       in one step); before the fix every one of them was 8 MiB (256 MiB against an L of 64)
 *   B12 [contract] (PR#9229 review table item 12, G11-03) an execution's parallel workers count in its budget: a
 *       worker's task joins the budget (memctx_budget_join ()), the grants it takes come out of what the budget has
 *       left -- by compare and swap, so workers starting together cannot each take the same remainder -- and go back
 *       on the worker inside the task; the sum is the budget plus a floor per operator that found it used up.  No
 *       budget to join: as before.  A task run on the pushing thread keeps that thread's budget.
 *   B10 [contract] no double count: reserve within the grant, shrink, memctx_grant_in_context and release each move
 *       the thread's exact sum to max (bytes - in_context, reserved) of the grant, never to bytes + reserved; a
 *       shrink gives the difference back at once; a grant not held moves nothing
 *   B11 [contract] the blocks kept outside contexts count in S (review r4924474659): blocks released into the
 *       thread's cache and into the pool leave S where it was, the trim takes out what the pool gives back to the
 *       system and leaves the rest in
 *   L1 [contract] large chunk: a block of the backend's own whatever its size (no malloc: 100 bytes take 16 KiB,
 *       64 KiB a block of 64 KiB, 3 MiB a segment of 3 MiB), the chunk at the block's first byte, counted in the
 *       context, the thread and the server by its block; memctx_free_large gives it back
 *   L2 [contract] calloc_large is zeroed: pages fresh from the system are left untouched (none becomes resident),
 *       a block the thread kept, written before, is cleared
 *   L3 [contract] reset frees the large chunks left, after the callbacks (which still read them); a ROW context
 *       with a chunk takes the slow reset; delete frees what is left; the counts return to the blocks alone
 *   L4 [contract] (debug build) a double free, a pointer that is no large chunk, a chunk freed by another thread:
 *       each detected and left alone
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (a thread_local state),
 * memctx_check_failed () (counts), memctx_debug_log_bypass () (no log), memctx_server_work_mem_limit () (the L a
 * case sets -- the real one reads memctx_server_work_mem_limit or computes it from the machine).  The range: 256 MiB,
 * thread cache 256 KiB, bypass 1 MiB, as memory_context.api.
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>

#include <sys/mman.h>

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

static uint64_t g_limit = 0;

uint64_t
memctx_server_work_mem_limit (void)
{
  return g_limit;
}

/* ---- hooks (hooks.cpp) ---- */
INT64 memctx_hook_server_reserved_raw (void);
INT64 memctx_hook_server_in_use_raw (void);
INT64 memctx_hook_server_cached_raw (void);

static const size_t MIB = (size_t) 1024 * 1024;
static const uint64_t GIB = (uint64_t) 1024 * 1024 * 1024;

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 256 * 1024, MIB };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_is_enabled ());
}

/* every thread's delta in the counters: what a grant reads after the trim */
static void
flush ()
{
  memctx_thread_trim (&tl_state);
}

/* ---------------------------------------------------------------------------------------- */
/* the formula */

TEST_CASE ("G1 unloaded: the ceiling exactly", "[contract]")
{
  const uint64_t L = 8 * GIB;
  const uint64_t ceilings[] = { 1, 32 * 1024, 2 * MIB, 8 * MIB, 128 * MIB, (uint64_t) 3 * GIB + 7 };

  for (uint64_t c : ceilings)
    {
      CHECK (memctx_grant_compute (c, 0, 0, L, 0, 0) == c);
      CHECK (memctx_grant_compute (c, MIB, L / 4, L, 0, 0) == c);
      CHECK (memctx_grant_compute (c, 256 * 1024, L / 2, L, 0, 0) == c);
    }
}

TEST_CASE ("G2 between L/2 and L: linear down to 1/16", "[contract]")
{
  const uint64_t L = 8 * GIB, c = 64 * MIB;

  CHECK (memctx_grant_compute (c, 0, L / 2 + L / 4, L, 0, 0) == c / 2);
  CHECK (memctx_grant_compute (c, 0, L / 2 + L / 8, L, 0, 0) == c / 4 * 3);
  /* (L - S) / (L/2) under 1/16: clamped */
  CHECK (memctx_grant_compute (c, 0, L - 1, L, 0, 0) == c / 16);
  CHECK (memctx_grant_compute (c, 0, L - L / 64, L, 0, 0) == c / 16);
  /* just over half: a hair under the ceiling, never above */
  CHECK (memctx_grant_compute (c, 0, L / 2 + 1, L, 0, 0) <= c);
  CHECK (memctx_grant_compute (c, 0, L / 2 + 1, L, 0, 0) >= c - 1);
}

TEST_CASE ("G3 at or past L: the floor", "[contract]")
{
  const uint64_t L = 8 * GIB, c = 64 * MIB;

  CHECK (memctx_grant_compute (c, MIB, L, L, 0, 0) == MIB);
  CHECK (memctx_grant_compute (c, MIB, 2 * L, L, 0, 0) == MIB);
  CHECK (memctx_grant_compute (c, 0, L, L, 0, 0) == 0);
}

TEST_CASE ("G4 floor and ceiling bounds", "[contract]")
{
  const uint64_t L = 8 * GIB;

  /* a floor above the ceiling is the ceiling (the hash join's 1 MiB floor under a 512 KiB parameter) */
  CHECK (memctx_grant_compute (512 * 1024, MIB, 0, L, 0, 0) == 512 * 1024);
  CHECK (memctx_grant_compute (512 * 1024, MIB, 2 * L, L, 0, 0) == 512 * 1024);
  CHECK (memctx_grant_compute (512 * 1024, MIB, L - 1, L, 0, 0) == 512 * 1024);
  /* ceiling / 16 under the floor: the floor */
  CHECK (memctx_grant_compute (8 * MIB, MIB, L - 1, L, 0, 0) == MIB);
  /* a budget used up does not go under the floor */
  CHECK (memctx_grant_compute (8 * MIB, MIB, 0, L, 4 * MIB, 4 * MIB) == MIB);
  CHECK (memctx_grant_compute (0, 0, 0, L, 0, 0) == 0);
}

TEST_CASE ("G5 query budget", "[contract]")
{
  const uint64_t L = 8 * GIB, c = 8 * MIB;

  CHECK (memctx_grant_compute (c, 0, 0, L, 0, 123456) == c);	/* Q 0: no limit, whatever is granted */
  CHECK (memctx_grant_compute (c, 0, 0, L, 20 * MIB, 0) == c);
  CHECK (memctx_grant_compute (c, 0, 0, L, 20 * MIB, 15 * MIB) == 5 * MIB);
  CHECK (memctx_grant_compute (c, 0, 0, L, 20 * MIB, 20 * MIB) == 0);
  CHECK (memctx_grant_compute (c, 0, 0, L, 20 * MIB, 30 * MIB) == 0);
  CHECK (memctx_grant_compute (c, 256 * 1024, 0, L, 20 * MIB, 30 * MIB) == 256 * 1024);
  /* the budget and the safety net together: the smaller */
  CHECK (memctx_grant_compute (c, 0, L / 2 + L / 4, L, 20 * MIB, 18 * MIB) == 2 * MIB);
  CHECK (memctx_grant_compute (c, 0, L / 2 + L / 4, L, 20 * MIB, 10 * MIB) == c / 2);
}

TEST_CASE ("G6 no safety net, and a random sweep", "[contract]")
{
  CHECK (memctx_grant_compute (8 * MIB, 0, 1000 * GIB, 0, 0, 0) == 8 * MIB);

  std::mt19937_64 rng (28848);
  int bad = 0;

  for (int i = 0; i < 200000; i++)
    {
      uint64_t L = (rng () % 4 == 0) ? 0 : (rng () % (64 * GIB)) + 1;
      uint64_t c = rng () % (256 * MIB);
      uint64_t f = rng () % (2 * MIB);
      uint64_t s = rng () % (80 * GIB);
      uint64_t q = (rng () % 3 == 0) ? 0 : rng () % (512 * MIB);
      uint64_t gr = rng () % (512 * MIB);
      uint64_t g = memctx_grant_compute (c, f, s, L, q, gr);
      uint64_t g_more_s = memctx_grant_compute (c, f, s + rng () % GIB, L, q, gr);
      uint64_t g_more_q = memctx_grant_compute (c, f, s, L, q, gr + rng () % (64 * MIB));
      uint64_t fl = (f > c) ? c : f;

      if (g < fl || g > c || g_more_s > g || g_more_q > g)
	{
	  bad++;
	}
      if (L > 0 && s <= L / 2 && q == 0 && g != c)
	{
	  bad++;
	}
    }
  CHECK (bad == 0);
}

/* ---------------------------------------------------------------------------------------- */
/* grants, budgets, reservations */

TEST_CASE ("B1 acquire and release without a budget", "[contract]")
{
  g_limit = 1024 * GIB;
  REQUIRE (tl_state.account == nullptr);
  MEMCTX_GRANT g;
  memset (&g, 0, sizeof (g));

  CHECK (memctx_grant_acquire (nullptr, &g, 8 * MIB, MIB) == 8 * MIB);
  CHECK (g.held);
  CHECK (g.budget == nullptr);
  memctx_grant_release (nullptr, &g);
  CHECK (!g.held);
  CHECK (g.bytes == 0);
  memctx_grant_release (nullptr, &g);	/* a second clear path: nothing */
  CHECK (!g.held);

  /* an acquire on a held grant (a restart without a clear) releases the old one first: one grant, one reservation */
  const int64_t r0 = tl_state.reserved;
  (void) memctx_grant_acquire (nullptr, &g, 8 * MIB, MIB);
  memctx_grant_reserve (nullptr, &g, 3 * MIB);
    (void) memctx_grant_acquire (nullptr, &g, 4 * MIB, MIB);
  CHECK (g.bytes == 4 * MIB);
  CHECK (g.reserved == 0);
  CHECK (tl_state.reserved == r0 + (int64_t) (4 * MIB));	/* the new grant alone: the old one went with its reservation */
  memctx_grant_release (nullptr, &g);
  CHECK (tl_state.reserved == r0);
  flush ();
}

TEST_CASE ("B2 budget: sum, shrink, release, nesting", "[contract]")
{
  g_limit = 1024 * GIB;
  MEMCTX_BUDGET outer, inner;
  MEMCTX_GRANT a, b, c, d;
  memset (&a, 0, sizeof (a));
  memset (&b, 0, sizeof (b));
  memset (&c, 0, sizeof (c));
  memset (&d, 0, sizeof (d));

  memctx_budget_begin (&tl_state, &outer, 20 * MIB);
  CHECK (tl_state.account == &outer);
  CHECK (memctx_grant_acquire (nullptr, &a, 8 * MIB, 0) == 8 * MIB);
  CHECK (memctx_grant_acquire (nullptr, &b, 8 * MIB, 0) == 8 * MIB);
  CHECK (outer.granted == 16 * MIB);
  CHECK (memctx_grant_acquire (nullptr, &c, 8 * MIB, MIB) == 4 * MIB);	/* the remainder */
  CHECK (outer.granted == 20 * MIB);
  CHECK (outer.peak == 20 * MIB);
  memctx_grant_shrink (nullptr, &a, 3 * MIB);
  CHECK (a.bytes == 3 * MIB);
  CHECK (outer.granted == 15 * MIB);
  memctx_grant_shrink (nullptr, &a, 5 * MIB);	/* not a growth */
  CHECK (a.bytes == 3 * MIB);

  /* a nested execution: at most what its parent has left (5 MiB) */
  memctx_budget_begin (&tl_state, &inner, 0);
  CHECK (inner.limit == 5 * MIB);
  CHECK (inner.parent == &outer);
  CHECK (memctx_grant_acquire (nullptr, &d, 8 * MIB, 0) == 5 * MIB);
  CHECK (inner.granted == 5 * MIB);
  CHECK (outer.granted == 15 * MIB);	/* the inner grant counts in the inner budget */
  memctx_grant_release (nullptr, &d);
  CHECK (inner.granted == 0);
  memctx_budget_end (&tl_state, &inner);
  CHECK (tl_state.account == &outer);

  memctx_grant_release (nullptr, &a);
  memctx_grant_release (nullptr, &b);
  memctx_grant_release (nullptr, &c);
  CHECK (outer.granted == 0);

  /* nothing left: the nested budget is 1 byte, not 0 (no limit) */
  CHECK (memctx_grant_acquire (nullptr, &a, 20 * MIB, 0) == 20 * MIB);
  memctx_budget_begin (&tl_state, &inner, 0);
  CHECK (inner.limit == 1);
  CHECK (memctx_grant_acquire (nullptr, &d, 8 * MIB, 256 * 1024) == 256 * 1024);	/* the floor */
  memctx_grant_release (nullptr, &d);
  memctx_budget_end (&tl_state, &inner);
  memctx_grant_release (nullptr, &a);

  const int before = g_check_failed.load ();
  memctx_budget_end (&tl_state, &outer);
  CHECK (g_check_failed.load () == before);
  CHECK (tl_state.account == nullptr);

#if !defined (NDEBUG)
  /* a grant alive when its execution ends is reported (qexec_execute_query ()'s debug check) */
  memctx_budget_begin (&tl_state, &outer, 0);
  (void) memctx_grant_acquire (nullptr, &a, 8 * MIB, 0);
  memctx_budget_end (&tl_state, &outer);
  CHECK (g_check_failed.load () == before + 1);
  CHECK (g_last_check.find ("outlived") != std::string::npos);
  memctx_grant_release (nullptr, &a);	/* stale budget: no write into it */
  CHECK (outer.granted == 8 * MIB);
#endif
  flush ();
}

TEST_CASE ("B3 reservations: exact per thread, batched to the server", "[contract]")
{
  g_limit = 1024 * GIB;
  flush ();
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int64_t r0 = tl_state.reserved;
  MEMCTX_GRANT g;
  memset (&g, 0, sizeof (g));

    /* the grant is in the server's counter when the acquire returns: no trim, no batch in between */
  (void) memctx_grant_acquire (nullptr, &g, 8 * MIB, 0);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) (8 * MIB));
  CHECK (tl_state.reserved == r0 + (int64_t) (8 * MIB));
  CHECK (tl_state.delta_reserved == 0);
  /* what the operator keeps within its grant is the memory the grant already counts */
  memctx_grant_reserve (nullptr, &g, 100 * 1024);
  memctx_grant_reserve (nullptr, &g, 8 * MIB);
  CHECK (g.reserved == (int64_t) (8 * MIB));
  CHECK (tl_state.reserved == r0 + (int64_t) (8 * MIB));
  CHECK (tl_state.delta_reserved == 0);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) (8 * MIB));
  /* past the grant: the excess only, batched as before */
  memctx_grant_reserve (nullptr, &g, 8 * MIB + 100 * 1024);
  CHECK (tl_state.reserved == r0 + (int64_t) (8 * MIB + 100 * 1024));
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) (8 * MIB));	/* under the batch: still the thread's */
  CHECK (tl_state.delta_reserved == 100 * 1024);
  memctx_grant_reserve (nullptr, &g, 10 * MIB);	/* +1.9 MiB: the batch passed */
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) (10 * MIB));
  CHECK (tl_state.delta_reserved == 0);
  memctx_grant_reserve (nullptr, &g, 10 * MIB - 4096);
  CHECK (tl_state.delta_reserved == -4096);
  CHECK (memctx_server_work_mem () >= (uint64_t) (10 * MIB - 4096));	/* flushes the caller */
  CHECK (tl_state.delta_reserved == 0);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) (10 * MIB - 4096));

  memctx_grant_release (nullptr, &g);
  CHECK (tl_state.reserved == r0);
  CHECK (g.reserved == 0);
  flush ();
  CHECK (memctx_hook_server_reserved_raw () == raw0);

  /* a grant not held reserves nothing (its release would not take it back) */
  memctx_grant_reserve (nullptr, &g, 5 * MIB);
  CHECK (tl_state.reserved == r0);
}

/* an operator as the executor runs one: start (grant, reserve), grow, clear (release) */
struct op
{
  MEMCTX_GRANT g;
  void start (uint64_t ceiling, int64_t est)
  {
    (void) memctx_grant_acquire (nullptr, &g, ceiling, MIB);
    memctx_grant_reserve (nullptr, &g, est);
  }
  void grow (int64_t bytes)
  {
    memctx_grant_reserve (nullptr, &g, bytes);
  }
  void clear ()
  {
    memctx_grant_release (nullptr, &g);
  }
};

TEST_CASE ("B4 every exit releases exactly once", "[contract]")
{
  g_limit = 1024 * GIB;
  flush ();
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int64_t r0 = tl_state.reserved;
  MEMCTX_BUDGET budget;
  op normal, error, restart, interrupted;
  memset (&normal, 0, sizeof (normal));
  memset (&error, 0, sizeof (error));
  memset (&restart, 0, sizeof (restart));
  memset (&interrupted, 0, sizeof (interrupted));

  memctx_budget_begin (&tl_state, &budget, 0);
  normal.start (8 * MIB, 3 * MIB);
  error.start (8 * MIB, 2 * MIB);
  restart.start (8 * MIB, 5 * MIB);
  interrupted.start (8 * MIB, 700 * 1024);
  normal.grow (6 * MIB);
  CHECK (budget.granted == 32 * MIB);

  /* the error path clears, then the final clear of the XASL clears again */
  error.clear ();
  error.clear ();
  /* a restart without a clear (a correlated rescan): the old grant goes first */
  restart.start (8 * MIB, 1 * MIB);
  CHECK (budget.granted == 24 * MIB);
  /* an interrupt after the reservation, before any growth */
  interrupted.clear ();
  normal.clear ();
  restart.clear ();
  restart.clear ();
  CHECK (budget.granted == 0);
  memctx_budget_end (&tl_state, &budget);
  CHECK (tl_state.reserved == r0);
  flush ();
  CHECK (memctx_hook_server_reserved_raw () == raw0);
}

TEST_CASE ("B5 stale budget pointers, nested release", "[contract]")
{
  g_limit = 1024 * GIB;
  MEMCTX_BUDGET b, inner;
  MEMCTX_GRANT stale, outer_g;
  memset (&stale, 0, sizeof (stale));
  memset (&outer_g, 0, sizeof (outer_g));

  /* a grant that names a budget whose execution is over */
  memctx_budget_begin (&tl_state, &b, 0);
  (void) memctx_grant_acquire (nullptr, &stale, 8 * MIB, 0);
  const uint64_t old_serial = b.serial;
  b.granted = 0;		/* as if the execution ended clean (its operators' clears ran) */
  memctx_budget_end (&tl_state, &b);

  /* the same object begun again for the next execution: a new serial, the old grant is no longer its */
  memctx_budget_begin (&tl_state, &b, 0);
  CHECK (b.serial != old_serial);
  (void) memctx_grant_acquire (nullptr, &outer_g, 2 * MIB, 0);
  CHECK (b.granted == 2 * MIB);
  memctx_grant_release (nullptr, &stale);
  CHECK (b.granted == 2 * MIB);

  /* an outer grant released while a nested execution runs: found through the chain */
  memctx_budget_begin (&tl_state, &inner, 0);
  memctx_grant_release (nullptr, &outer_g);
  CHECK (b.granted == 0);
  CHECK (inner.granted == 0);
  memctx_budget_end (&tl_state, &inner);
  memctx_budget_end (&tl_state, &b);
  flush ();
}

TEST_CASE ("B6 pressure shrinks the next grant", "[contract]")
{
  flush ();
  g_limit = 64 * MIB;
  MEMCTX_GRANT big, next;
  memset (&big, 0, sizeof (big));
  memset (&next, 0, sizeof (next));

    /* S past L/2: an operator holds a grant of 40 MiB (in S from its acquire; what it reserves of it adds nothing) */
  CHECK (memctx_grant_acquire (nullptr, &big, 40 * MIB, 0) == 40 * MIB);
  memctx_grant_reserve (nullptr, &big, 40 * MIB);
  const INT64 s =
    memctx_hook_server_in_use_raw () + memctx_hook_server_cached_raw () + memctx_hook_server_reserved_raw ();
  REQUIRE (s > (INT64) (32 * MIB));
  const uint64_t want = memctx_grant_compute (8 * MIB, MIB, (uint64_t) s, g_limit, 0, 0);
  CHECK (memctx_grant_acquire (nullptr, &next, 8 * MIB, MIB) == want);
  CHECK (want < 8 * MIB);
  CHECK (want >= 8 * MIB / 16);
  memctx_grant_release (nullptr, &next);

  /* the reservation goes: the ceiling again */
  memctx_grant_release (nullptr, &big);
  flush ();
    const INT64 s2 =
    memctx_hook_server_in_use_raw () + memctx_hook_server_cached_raw () + memctx_hook_server_reserved_raw ();
  REQUIRE (s2 <= (INT64) (32 * MIB));
  CHECK (memctx_grant_acquire (nullptr, &next, 8 * MIB, MIB) == 8 * MIB);
  memctx_grant_release (nullptr, &next);
  g_limit = 1024 * GIB;
}

TEST_CASE ("B7 a release on another thread keeps the sum", "[contract]")
{
  g_limit = 1024 * GIB;
  flush ();
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  MEMCTX_BUDGET mine;
  MEMCTX_GRANT big, small;
  memset (&big, 0, sizeof (big));
  memset (&small, 0, sizeof (small));

  memctx_budget_begin (&tl_state, &mine, 0);
  (void) memctx_grant_acquire (nullptr, &big, 8 * MIB, 0);
  (void) memctx_grant_acquire (nullptr, &small, 8 * MIB, 0);
    memctx_grant_reserve (nullptr, &big, 11 * MIB);	/* 3 MiB past its grant: flushed */
  memctx_grant_reserve (nullptr, &small, 8 * MIB + 100 * 1024);	/* 100 KiB past: this thread's delta */
  const int64_t my_delta = tl_state.delta_reserved;
  CHECK (my_delta == 100 * 1024);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) (16 * MIB + 3 * MIB));

  int64_t other_delta = 0, other_reserved = 0;
  bool other_saw_budget = true;
  std::thread t ([&] ()
  {
    other_saw_budget = (tl_state.account != nullptr);
    memctx_grant_release (nullptr, &big);
    memctx_grant_release (nullptr, &small);
    other_delta = tl_state.delta_reserved;
    other_reserved = tl_state.reserved;
    memctx_thread_trim (&tl_state);
  });
  t.join ();
  CHECK (!other_saw_budget);
    CHECK (other_reserved == -(int64_t) (16 * MIB + 3 * MIB + 100 * 1024));
    /* I1: the counter plus both threads' deltas is where it was before the grants (each release on the other thread
   * passed the batch, so it left no delta there; this thread still holds its 100 KiB) */
  CHECK (other_delta == 0);
  CHECK (memctx_hook_server_reserved_raw () + my_delta == raw0);
  flush ();
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  /* this thread's budget still counts the grants (the other thread could not reach it): what qexec_execute_query's
   * debug check reports -- and why a worker must not release the leader's grant (xasl_merge_stats ()) */
  CHECK (mine.granted == 16 * MIB);
  mine.granted = 0;
  memctx_budget_end (&tl_state, &mine);
    /* the exact sum of this thread kept what its grants held: give it back for the next cases */
  tl_state.reserved -= (int64_t) (16 * MIB + 3 * MIB + 100 * 1024);
}

#if !defined (NDEBUG)
TEST_CASE ("B8 (debug) a reserve or a release off the grant's thread stops at its site", "[contract]")
{
  g_limit = 1024 * GIB;
  flush ();
  MEMCTX_GRANT g;
  memset (&g, 0, sizeof (g));

  (void) memctx_grant_acquire (nullptr, &g, 8 * MIB, 0);
  memctx_grant_reserve (nullptr, &g, 4096);
  CHECK (g.owner == &tl_state);
  const int before = g_check_failed.load ();
  std::string reserve_msg, release_msg;
  std::thread t ([&] ()
  {
        memctx_grant_reserve (nullptr, &g, 8192);	/* not the grant's thread (within the grant: no sum moves) */
    reserve_msg = g_last_check;
    memctx_grant_release (nullptr, &g);	/* the grant's 8 MiB off a thread that holds none: both checks */
    release_msg = g_last_check;
    memctx_thread_trim (&tl_state);
  });
  t.join ();
  CHECK (g_check_failed.load () == before + 3);
  CHECK (reserve_msg.find ("another thread than its grant") != std::string::npos);
  CHECK (release_msg.find ("released more than it reserved") != std::string::npos);
    /* this thread's exact sum kept the grant: give it back for the next cases */
  tl_state.reserved -= (int64_t) (8 * MIB);
  flush ();
}
#endif

/* the grants of n operators that start one after another, none of which has allocated yet */
static uint64_t
start_together (MEMCTX_GRANT *g, int n, uint64_t ceiling, uint64_t *last)
{
  uint64_t sum = 0;

  for (int i = 0; i < n; i++)
    {
      memset (&g[i], 0, sizeof (g[i]));
      *last = memctx_grant_acquire (nullptr, &g[i], ceiling, 0);
      sum += *last;
    }
  return sum;
}

TEST_CASE ("B9 operators starting together cannot all take their ceilings", "[contract]")
{
  flush ();
  g_limit = 64 * MIB;
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const INT64 s0 = memctx_hook_server_in_use_raw () + memctx_hook_server_cached_raw () + raw0;
  REQUIRE (s0 < (INT64) (8 * MIB));	/* the suite's own blocks: well under L / 2 */
  enum { N = 32 };
  static MEMCTX_GRANT g[N];
  uint64_t last = 0;

  /* one thread, in a row: nobody reserved a byte, yet each sees the grants before it */
  uint64_t sum = start_together (g, N, 8 * MIB, &last);
  CHECK (g[0].bytes == 8 * MIB);	/* an unloaded server: the ceiling, as before */
  CHECK (sum <= g_limit + 8 * MIB);	/* before: 32 x 8 MiB = 256 MiB */
  CHECK (sum >= g_limit / 2);
  CHECK (last == 0);		/* S at L: the floor */
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) sum);
  for (int i = 1; i < N; i++)
    {
      CHECK (g[i].bytes <= g[i - 1].bytes);
    }
  for (int i = 0; i < N; i++)
    {
      memctx_grant_release (nullptr, &g[i]);
    }
  flush ();
  CHECK (memctx_hook_server_reserved_raw () == raw0);

  /* eight threads at once, four grants each: decided and counted in one step, so the bound is the same */
  enum { T = 8, PER = 4 };
  static MEMCTX_GRANT tg[T][PER];
  std::atomic<uint64_t> total {0};
  std::atomic<int> ready {0};
  std::atomic<bool> go {false}, done {false};
  std::thread th[T];
  for (int t = 0; t < T; t++)
    {
      th[t] = std::thread ([&, t] ()
      {
	uint64_t mine = 0, l = 0;
	ready++;
	while (!go.load ())
	  {
	    std::this_thread::yield ();
	  }
	mine = start_together (tg[t], PER, 8 * MIB, &l);
	total += mine;
	ready--;
	while (!done.load ())
	  {
	    std::this_thread::yield ();
	  }
	for (int i = 0; i < PER; i++)
	  {
	    memctx_grant_release (nullptr, &tg[t][i]);
	  }
	memctx_thread_trim (&tl_state);
      });
    }
  while (ready.load () != T)
    {
      std::this_thread::yield ();
    }
  go = true;
  while (ready.load () != 0)
    {
      std::this_thread::yield ();
    }
  CHECK (total.load () <= g_limit + 8 * MIB);
  CHECK (total.load () >= g_limit / 2);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) total.load ());
  done = true;
  for (int t = 0; t < T; t++)
    {
      th[t].join ();
    }
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  g_limit = 1024 * GIB;
}

TEST_CASE ("B12 an execution's workers count their grants in its budget", "[contract]")
{
  g_limit = 1024 * GIB;		/* no safety net here: the budget alone decides */
  flush ();
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int checks0 = g_check_failed.load ();
  const uint64_t Q = 32 * MIB, CEILING = 8 * MIB, FLOOR = 256 * 1024;
  MEMCTX_BUDGET budget;
  memctx_budget_begin (&tl_state, &budget, Q);

  /* the leader's operator first, as a parallel scan's GROUP BY takes its table's grant before the workers start */
  MEMCTX_GRANT leader;
  memset (&leader, 0, sizeof (leader));
  REQUIRE (memctx_grant_acquire (nullptr, &leader, CEILING, FLOOR) == CEILING);
  CHECK (budget.granted == CEILING);

  /* eight workers' tasks: each joins the budget, starts four operators with the others, clears them, leaves */
  enum { T = 8, PER = 4 };
  static MEMCTX_GRANT wg[T][PER];
  memset (wg, 0, sizeof (wg));
  std::atomic<uint64_t> total {0};
  std::atomic<int> ready {0}, at_floor {0}, joined_ok {0};
  std::atomic<bool> go {false}, clear {false};
  std::thread th[T];
  for (int t = 0; t < T; t++)
    {
      th[t] = std::thread ([&, t] ()
      {
	MEMCTX_BUDGET *saved = memctx_budget_join (&tl_state, &budget);

	if (saved == nullptr && tl_state.account == &budget)
	  {
	    joined_ok++;
	  }
	ready++;
	while (!go.load ())
	  {
	    std::this_thread::yield ();
	  }
	for (int i = 0; i < PER; i++)
	  {
	    const uint64_t bytes = memctx_grant_acquire (nullptr, &wg[t][i], CEILING, FLOOR);

	    total += bytes;
	    if (bytes == FLOOR)
	      {
		at_floor++;
	      }
	  }
	ready--;
	while (!clear.load ())
	  {
	    std::this_thread::yield ();
	  }
	/* half shrink first (a hash list scan's table), all release: on the thread that took them, inside the task */
	for (int i = 0; i < PER; i++)
	  {
	    if (i % 2 == 0)
	      {
		memctx_grant_shrink (nullptr, &wg[t][i], wg[t][i].bytes / 2);
	      }
	    memctx_grant_release (nullptr, &wg[t][i]);
	  }
	memctx_budget_leave (&tl_state, &budget, saved);
	if (tl_state.account != nullptr || tl_state.reserved != 0)
	  {
	    joined_ok--;
	  }
	memctx_thread_trim (&tl_state);
      });
    }
  while (ready.load () != T)
    {
      std::this_thread::yield ();
    }
  go = true;
  while (ready.load () != 0)
    {
      std::this_thread::yield ();
    }
  CHECK (joined_ok.load () == T);
  /* the workers' grants are in the budget with the leader's: taken from what it had left by compare and swap, so
   * no two workers took the same remainder -- the sum is the budget and a floor for each operator that found it used
   * up, never T x PER ceilings (256 MiB, what the workers got before they shared the budget) */
  const uint64_t sum = CEILING + total.load ();
  CHECK (MEMCTX_ATOMIC_LOAD (&budget.granted) == sum);
  CHECK (sum <= Q + (uint64_t) at_floor.load () * FLOOR);
  CHECK (sum >= Q);
  CHECK (at_floor.load () >= T * PER - 4);	/* 24 MiB were left: three ceilings, or a few more cut ones */
  CHECK (budget.peak == sum);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) sum);

  clear = true;
  for (int t = 0; t < T; t++)
    {
      th[t].join ();
    }
  CHECK (joined_ok.load () == T);
  /* every worker's grant left the budget; the leader's is still there */
  CHECK (MEMCTX_ATOMIC_LOAD (&budget.granted) == CEILING);
  CHECK (memctx_hook_server_reserved_raw () == raw0 + (INT64) CEILING);
  memctx_grant_release (nullptr, &leader);
  CHECK (budget.granted == 0);
  memctx_budget_end (&tl_state, &budget);
  flush ();
  CHECK (memctx_hook_server_reserved_raw () == raw0);
  CHECK (g_check_failed.load () == checks0);

  /* a task of a thread outside any execution (no budget to join) is as before: the safety net alone */
  MEMCTX_BUDGET *saved = memctx_budget_join (&tl_state, nullptr);
  CHECK (saved == nullptr);
  MEMCTX_GRANT g;
  memset (&g, 0, sizeof (g));
  CHECK (memctx_grant_acquire (nullptr, &g, CEILING, FLOOR) == CEILING);
  CHECK (g.budget == nullptr);
  memctx_grant_release (nullptr, &g);
  memctx_budget_leave (&tl_state, nullptr, saved);
  /* a task run on the pushing thread itself (no worker free) keeps that thread's budget across it */
  memctx_budget_begin (&tl_state, &budget, Q);
  saved = memctx_budget_join (&tl_state, &budget);
  CHECK (saved == &budget);
  memctx_budget_leave (&tl_state, &budget, saved);
  CHECK (tl_state.account == &budget);
  memctx_budget_end (&tl_state, &budget);
  CHECK (tl_state.account == nullptr);
  CHECK (g_check_failed.load () == checks0);
}

TEST_CASE ("B10 a grant and what its operator reports count once", "[contract]")
{
  g_limit = 1024 * GIB;
  flush ();
  const INT64 raw0 = memctx_hook_server_reserved_raw ();
  const int64_t r0 = tl_state.reserved;
  MEMCTX_BUDGET budget;
  MEMCTX_GRANT g;
  memset (&g, 0, sizeof (g));
  auto held = [&] () { return tl_state.reserved - r0; };

  memctx_budget_begin (&tl_state, &budget, 0);
  (void) memctx_grant_acquire (nullptr, &g, 8 * MIB, 0);
  CHECK (held () == (int64_t) (8 * MIB));
  /* the hash join's order: its estimate at the start, its table at the end -- never the grant plus the table */
  memctx_grant_reserve (nullptr, &g, 6 * MIB);
  CHECK (held () == (int64_t) (8 * MIB));
  memctx_grant_reserve (nullptr, &g, 2 * MIB);
  CHECK (held () == (int64_t) (8 * MIB));
  /* a shrink to what it keeps gives the rest back at once, to the server and to the budget */
  memctx_grant_shrink (nullptr, &g, 2 * MIB);
  CHECK (held () == (int64_t) (2 * MIB));
  CHECK (budget.granted == 2 * MIB);
  /* past the (shrunk) grant: what it keeps */
  memctx_grant_reserve (nullptr, &g, 3 * MIB);
  CHECK (held () == (int64_t) (3 * MIB));
  memctx_grant_reserve (nullptr, &g, 0);
  CHECK (held () == (int64_t) (2 * MIB));
  memctx_grant_release (nullptr, &g);
  CHECK (held () == 0);

  /* an operator whose memory is a context's: the blocks count it, the grant stops counting that much ahead */
  (void) memctx_grant_acquire (nullptr, &g, 8 * MIB, 0);
  memctx_grant_in_context (nullptr, &g, 3 * MIB);
  CHECK (g.in_context == 3 * MIB);
  CHECK (held () == (int64_t) (5 * MIB));
  memctx_grant_reserve (nullptr, &g, 1 * MIB);	/* and a part outside contexts, within what is left of the grant */
  CHECK (held () == (int64_t) (5 * MIB));
  memctx_grant_reserve (nullptr, &g, 6 * MIB);	/* outside part past what is left */
  CHECK (held () == (int64_t) (6 * MIB));
  memctx_grant_reserve (nullptr, &g, 0);
  memctx_grant_in_context (nullptr, &g, 20 * MIB);	/* the context outgrew the grant: nothing ahead */
  CHECK (held () == 0);
  memctx_grant_in_context (nullptr, &g, 0);	/* the context was reset */
  CHECK (held () == (int64_t) (8 * MIB));
  memctx_grant_release (nullptr, &g);
  CHECK (held () == 0);
  CHECK (budget.granted == 0);

  /* a grant not held moves nothing */
  memctx_grant_in_context (nullptr, &g, 4 * MIB);
  memctx_grant_shrink (nullptr, &g, 1);
  CHECK (held () == 0);
  CHECK (g.in_context == 0);
  memctx_budget_end (&tl_state, &budget);
  flush ();
  CHECK (memctx_hook_server_reserved_raw () == raw0);
}

TEST_CASE ("B11 the blocks kept outside contexts count in the server's work memory", "[contract]")
{
  backend ();
  g_limit = 1024 * GIB;
  flush ();
  const uint64_t s0 = memctx_server_work_mem ();
  MEMCTX_POOL_STATS pool0, pool1;
  memctx_pool_stats (&pool0);
  /* what the thread and the pool have free with its pages: already in S, and taken before fresh memory */
  const int64_t idle0 = (int64_t) (tl_state.cached_bytes + pool0.resident_bytes);
  MEMCTX *ctx = memctx_create (nullptr, "B11", MEMCTX_ARENA, nullptr);
  REQUIRE (ctx != nullptr);

  /* 2 MiB of arena blocks: past the thread's cache (256 KiB here), so most of them go to the pool at the reset */
  for (int i = 0; i < 2048; i++)
    {
      REQUIRE (memctx_alloc (ctx, 1024) != nullptr);
    }
  const uint64_t s_full = memctx_server_work_mem ();
  CHECK ((int64_t) s_full >= (int64_t) s0 + (int64_t) (2 * MIB) - idle0);
  CHECK (s_full >= s0);
  memctx_reset (ctx);
  CHECK (tl_state.cached_bytes <= (size_t) 256 * 1024);
  /* released by the context, still the server's -- the thread's, or free in the pool: S did not move (before: it
   * fell by what went to the cache) */
  CHECK (memctx_server_work_mem () == s_full);
  memctx_delete (ctx);
  CHECK (memctx_server_work_mem () == s_full);
  /* the trim gives back what the pool keeps past its allowance: that much leaves S, the rest stays in */
  memctx_pool_stats (&pool0);
  memctx_thread_trim (&tl_state);
  memctx_pool_stats (&pool1);
  CHECK (pool1.resident_bytes <= pool0.resident_bytes);
  CHECK (memctx_server_work_mem () == s_full - (pool0.resident_bytes - pool1.resident_bytes));
  CHECK (memctx_hook_server_cached_raw () >= (INT64) tl_state.cached_bytes);
}

/* ---------------------------------------------------------------------------------------- */
/* large chunks */

TEST_CASE ("L1 a large chunk is a block of the backend's, counted where its context is", "[contract]")
{
  backend ();
  flush ();
  MEMCTX *ctx = memctx_create (nullptr, "L1", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  const size_t c0 = memctx_mem_allocated (ctx, false), t0 = tl_state.mem_allocated;
  const size_t s0 = memctx_server_mem_allocated ();

  char *p = (char *) memctx_alloc_large (ctx, 3 * MIB);
  REQUIRE (p != nullptr);
  CHECK (((uintptr_t) p % MIB) == 0);	/* a segment of its own, the chunk at its first byte */
  CHECK (memctx_owns_ptr (p));		/* the backend's: not malloc's */
  CHECK ((memctx_ptr_page (p) & MEMCTX_PAGE_ORDER_MASK) == MEMCTX_ORDER_DEDICATED);
  CHECK (!memctx_owns_ptr (p + 3 * MIB));	/* just its pages */
  memset (p, 0x5a, 3 * MIB);
  CHECK (memctx_mem_allocated (ctx, false) == c0 + 3 * MIB);
  CHECK (tl_state.mem_allocated == t0 + 3 * MIB);
  CHECK (memctx_server_mem_allocated () == s0 + 3 * MIB);
  CHECK (ctx->large_blocks != nullptr);
  CHECK (memctx_ptr_context (&tl_state, p) == ctx);

  /* below 1 MiB: a block of the power of two that holds it, 16 KiB at least */
  char *small = (char *) memctx_alloc_large (ctx, 100);
  char *mid = (char *) memctx_alloc_large (ctx, 64 * 1024);
  REQUIRE ((small && mid));
  CHECK (memctx_owns_ptr (small));
  CHECK ((memctx_ptr_page (small) & MEMCTX_PAGE_ORDER_MASK) == 2);
  CHECK ((memctx_ptr_page (mid) & MEMCTX_PAGE_ORDER_MASK) == 4);
  CHECK (((uintptr_t) mid % (64 * 1024)) == 0);
  memset (small, 1, 100);
  memset (mid, 2, 64 * 1024);
  CHECK (memctx_mem_allocated (ctx, false) == c0 + 3 * MIB + 16 * 1024 + 64 * 1024);
  CHECK (memctx_server_mem_allocated () == s0 + 3 * MIB + 16 * 1024 + 64 * 1024);

  memctx_free_large (mid);
  memctx_free_large (p);
  memctx_free_large (small);
  CHECK (memctx_mem_allocated (ctx, false) == c0);
  CHECK (tl_state.mem_allocated == t0);
  CHECK (memctx_server_mem_allocated () == s0);
  CHECK (ctx->large_blocks == nullptr);
  CHECK (memctx_ptr_context (&tl_state, p) == nullptr);
  memctx_delete (ctx);
  CHECK (tl_state.live_contexts == 0);
}

/* pages of [p, p + bytes) the process has in memory */
static size_t
resident_pages (void *p, size_t bytes)
{
  std::vector<unsigned char> vec (bytes / 4096);
  size_t n = 0;

  REQUIRE (mincore (p, bytes, vec.data ()) == 0);
  for (unsigned char v:vec)
    {
      n += (v & 1);
    }
  return n;
}

TEST_CASE ("L2 calloc_large is zeroed, and writes only where it must", "[contract]")
{
  backend ();
  flush ();
  MEMCTX *ctx = memctx_create (nullptr, "L2", MEMCTX_ARENA, nullptr);
  REQUIRE (ctx != nullptr);
  /* a size no case before this one took: a segment fresh from the system, whose pages read zero as they are --
   * none of them is written (a large table costs the pages its rows touch) */
  unsigned char *z = (unsigned char *) memctx_calloc_large (ctx, 2 * MIB + 3 * 4096);
  REQUIRE (z != nullptr);
  CHECK (resident_pages (z, 2 * MIB + 3 * 4096) == 0);
  size_t nonzero = 0;
  for (size_t i = 0; i < 2 * MIB + 3 * 4096; i++)
    {
      nonzero += (z[i] != 0);
    }
  CHECK (nonzero == 0);
  memset (z, 0xee, 2 * MIB + 3 * 4096);
  memctx_free_large (z);

  /* the same segment again, still the server's and full of the bytes above: cleared */
  unsigned char *z2 = (unsigned char *) memctx_calloc_large (ctx, 2 * MIB + 3 * 4096);
  CHECK (z2 == z);
  nonzero = 0;
  for (size_t i = 0; i < 2 * MIB + 3 * 4096; i++)
    {
      nonzero += (z2[i] != 0);
    }
  CHECK (nonzero == 0);
  memctx_free_large (z2);

  /* a block the thread kept, written before: cleared for the bytes asked */
  unsigned char *b = (unsigned char *) memctx_alloc_large (ctx, 64 * 1024);
  REQUIRE (b != nullptr);
  memset (b, 0xdd, 64 * 1024);
  memctx_free_large (b);
  unsigned char *b2 = (unsigned char *) memctx_calloc_large (ctx, 60000);
  CHECK (b2 == b);
  nonzero = 0;
  for (size_t i = 0; i < 60000; i++)
    {
      nonzero += (b2[i] != 0);
    }
  CHECK (nonzero == 0);
  memctx_free_large (b2);
  memctx_delete (ctx);
}

static int g_seen = -1;

static void
read_first_byte (void *arg)
{
  g_seen = *(unsigned char *) arg;
}

TEST_CASE ("L3 reset and delete free what is left", "[contract]")
{
  backend ();
  flush ();
  const size_t t0 = tl_state.mem_allocated;
  const size_t s0 = memctx_server_mem_allocated ();
  MEMCTX *row = memctx_create (nullptr, "L3", MEMCTX_ARENA, nullptr);
  REQUIRE (row != nullptr);
  (void) memctx_alloc (row, 64);
  const size_t blocks = memctx_mem_allocated (row, false);
  CHECK (!row->reset_slow);

  unsigned char *a = (unsigned char *) memctx_alloc_large (row, MIB + MIB / 2);
  unsigned char *b = (unsigned char *) memctx_alloc_large (row, 3000);
  REQUIRE ((a && b));
  a[0] = 0x42;
  CHECK (row->reset_slow);	/* the reset must not take the rewind-only path */
  MEMCTX_CALLBACK cb;
  memctx_register_reset_callback (row, &cb, read_first_byte, a);
  g_seen = -1;
  memctx_reset (row);
  CHECK (g_seen == 0x42);	/* the callback ran before the chunk went */
  CHECK (row->large_blocks == nullptr);
  CHECK (memctx_mem_allocated (row, false) == blocks);
  CHECK (!row->reset_slow);

  (void) memctx_alloc_large (row, 2 * MIB);
  (void) memctx_calloc_large (row, 64 * 1024);
  CHECK (tl_state.mem_allocated == t0 + blocks + 2 * MIB + 64 * 1024);
  memctx_delete (row);
  CHECK (tl_state.mem_allocated == t0);
  CHECK (tl_state.live_contexts == 0);
  CHECK (memctx_server_mem_allocated () == s0);
}

#if !defined (NDEBUG)
TEST_CASE ("L4 debug checks of large chunks", "[contract]")
{
  backend ();
  MEMCTX *ctx = memctx_create (nullptr, "L4", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  int before = g_check_failed.load ();

  /* freed twice: the block waits in the thread's cache, no context holds it -- refused by its head */
  void *p = memctx_alloc_large (ctx, 256);
  memctx_free_large (p);
  CHECK (g_check_failed.load () == before);
  memctx_free_large (p);
  CHECK (g_check_failed.load () == before + 1);
  CHECK (g_last_check.find ("released its block") != std::string::npos);

  /* a pointer that is no chunk of the backend's at all */
  static uint64_t not_a_chunk[16];
  memset (not_a_chunk, 0, sizeof (not_a_chunk));
  memctx_free_large (&not_a_chunk[8]);
  CHECK (g_check_failed.load () == before + 2);
  CHECK (g_last_check.find ("no segment holds") != std::string::npos);

  /* an address inside a large chunk: not the chunk */
  char *in = (char *) memctx_alloc_large (ctx, 64 * 1024);
  memctx_free_large (in + 4096);
  CHECK (g_check_failed.load () == before + 3);
  CHECK (g_last_check.find ("inside a large chunk") != std::string::npos);
  memctx_free_large (in);
  CHECK (g_check_failed.load () == before + 3);

  /* another thread's chunk: refused, left linked */
  void *q = memctx_alloc_large (ctx, 4096);
  std::thread t ([q] ()
  {
    memctx_free_large (q);
  });
  t.join ();
  CHECK (g_check_failed.load () == before + 4);
  CHECK (g_last_check.find ("does not own") != std::string::npos);
  CHECK (ctx->large_blocks != nullptr);
  memctx_free_large (q);
  CHECK (ctx->large_blocks == nullptr);
  memctx_delete (ctx);
}
#endif
