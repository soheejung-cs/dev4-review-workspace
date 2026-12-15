/*
 * CBRD-28848 phase 1 -- a late free of a row value stays a no-op when the range runs out of fresh slots
 * (src/base/memory_context.c, server; found by the TLA+ model tla/base/memctx, MemCtxBackend backend_latefree*, D1).
 *
 * memory_context.h: "a late free of a row value ... always finds a ROW header and does nothing".  memctx_free () reads
 * the header of the slot the value lies in.  When the range has no fresh slot left, memctx_global_get () used to
 * merge adjacent free runs of the kind (memctx_coalesce ()), ROW runs included: a slot that started a ROW run became
 * the inside of a longer run, its "header" some later value's bytes -- read as GENERAL, the late free went into a free
 * list through a garbage owner.  Only GENERAL runs may merge.
 *
 *   C1  [contract] a range used up by GENERAL and ROW one-slot runs, all given back (thread cache 0, trim); a
 *       two-slot ROW value then: it takes no slot that started a ROW run except as its own first slot (or the
 *       request is refused and the caller takes the private heap); with that value filled with 0x01 bytes, every old
 *       row value's slot still reads a ROW or a zero header, and its late free does nothing (no check fails, the new
 *       value's bytes unchanged)
 *   C2  [contract] in the same range a two-slot GENERAL chunk is served by merging GENERAL runs: GENERAL coalescing
 *       still works
 *   C3  [contract] (PR#9229 review, r4924474585) the merged run covers the slot an old one-slot GENERAL run started:
 *       with the new chunk filled with 0x01 bytes -- read as a block header they would name a GENERAL block of a
 *       context at 0x0101..., which the code before the slot states followed -- a late free, a liveness test and a
 *       realloc of the old address are settled by the slot states (a GENERAL slot that starts no run): refused,
 *       counted, the new chunk's bytes unchanged
 *
  *   C4  [contract] (PR#9229 self review G2-04) a used-up range says so and does not pay for it at every request: the
 *       error log line of a refusal is written at the first one and at each power of two of their count (release
 *       builds too), and a request the merged runs cannot serve does not merge again until a GENERAL run came back
 *       to the range (a ROW run coming back does not count: ROW runs never merge)
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (thread_local state),
 * memctx_check_failed () (counts), memctx_debug_log_bypass () (no log), memctx_log_refusal () (records its
 * arguments instead of writing the error log).  The range is 64 MiB (memctx_reserve_size's
 * minimum, 1024 slots), thread cache 0 (every released run waits on the pending list until the trim).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

/* ---- fakes ---- */
static thread_local MEMCTX_THREAD tl_state;

MEMCTX_THREAD *
memctx_get_thread_state (cubthread::entry *)
{
  return &tl_state;
}

static int g_check_failed = 0;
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

/* the range's refusals as the error log would get them */
static std::vector<INT64> g_logged;

void
memctx_log_refusal (INT64 n, uint32_t, int)
{
  g_logged.push_back (n);
}

/* ---- hooks (hooks.cpp, appended to the TU) ---- */
size_t memctx_hook_fresh_slots (void);
size_t memctx_hook_range_slots (void);
bool memctx_hook_general_dirty (void);
INT64 memctx_hook_refusals (void);

static const size_t RESERVE = (size_t) 64 << 20;

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, RESERVE, 0, (size_t) 1 << 20 };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_hook_range_slots () == RESERVE / MEMCTX_SLOT_SIZE);
}

static size_t
slot_of (const void *p)
{
  return (size_t) (((const char *) p - memctx_Range_start) >> MEMCTX_SLOT_SHIFT);
}

static MEMCTX *g_gen;
static std::vector<void *> g_gen_chunks;
static void *g_merged;		/* C2's two-slot chunk, kept for C3 */

TEST_CASE ("C1 ROW runs never merge: a late free of an old row value stays a no-op", "[contract]")
{
  backend ();
  g_check_failed = 0;

  /* 64 GENERAL one-slot runs (large chunks), then ROW one-slot runs until the range has no fresh slot */
  g_gen = memctx_create (nullptr, "gen", MEMCTX_GENERAL, nullptr);
  REQUIRE (g_gen != nullptr);
  for (int i = 0; i < 64; i++)
    {
      void *c = memctx_alloc (g_gen, 20000);
      REQUIRE (c != nullptr);
      g_gen_chunks.push_back (c);
    }
  MEMCTX *row = memctx_create (nullptr, "row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  std::vector<char *> olds;	/* the first value of every ROW block but the keeper */
  std::set<size_t> row_starts;
  const MEMCTX_BLOCK *last = nullptr;
  for (;;)
    {
      char *v = (char *) memctx_alloc (row, 16000);
      if (v == nullptr)
	{
	  break;
	}
      const MEMCTX_BLOCK *blk = memctx_block_of (v);
      if (blk != last)
	{
	  memcpy (v, "old row value", 14);
	  if (blk != row->keeper)
	    {
	      olds.push_back (v);
	    }
	  row_starts.insert (slot_of (blk));
	  last = blk;
	}
    }
  REQUIRE (memctx_hook_fresh_slots () == 0);
  REQUIRE (olds.size () > 100);

  /* give every run back to the range: the GENERAL chunks, the ROW blocks but the keeper (the rewind), then the end of
   * the query returns the pending runs */
  for (void *c : g_gen_chunks)
    {
      memctx_free (c);
    }
  memctx_reset (row);
  memctx_thread_trim (&tl_state);
  REQUIRE (tl_state.pending_bytes == 0);
  REQUIRE (memctx_hook_fresh_slots () == 0);

  /* a row value above a block: a run of two slots, which only merged free runs could give now */
  const size_t big_size = 100000;
  unsigned char *big = (unsigned char *) memctx_alloc (row, big_size);
  if (big != nullptr)
    {
      const MEMCTX_BLOCK *bb = memctx_block_of (big);
      const size_t first = slot_of (bb);
      CHECK (bb->kind == MEMCTX_ROW);
      for (size_t s = first + 1; s < first + bb->nslots; s++)
	{
	  INFO ("slot " << s << " started a ROW run and is now inside the run at " << first);
	  CHECK (row_starts.count (s) == 0);
	}
      memset (big, 0x01, big_size);	/* a header read from these bytes names GENERAL */
    }

    /* every old row value: its slot is still a ROW slot (asked of the slot states: a run the range holds free may
   * have lost its access, it is not read), and its late free does nothing */
  int bad = 0;
  for (char *v : olds)
    {
      if ((memctx_ptr_slot (v) & MEMCTX_SLOT_KIND_MASK) != MEMCTX_ROW)
	{
	  bad++;
	  continue;		/* its free would be taken for a GENERAL chunk's */
	}
      memctx_free (v);
    }
  CHECK (bad == 0);
  CHECK (g_check_failed == 0);
  if (big != nullptr)
    {
      bool intact = true;
      for (size_t i = 0; i < big_size; i++)
	{
	  intact = intact && big[i] == 0x01;
	}
      CHECK (intact);
    }
  memctx_delete (row);
}

TEST_CASE ("C2 GENERAL runs still merge when the range is used up", "[contract]")
{
  backend ();
  REQUIRE (g_gen != nullptr);
  REQUIRE (memctx_hook_fresh_slots () == 0);
  /* the 64 GENERAL one-slot runs C1 gave back are neighbours: a two-slot chunk comes out of merging them */
  void *c = memctx_alloc (g_gen, 100000);
  REQUIRE (c != nullptr);
  const MEMCTX_BLOCK *blk = memctx_block_of (c);
  CHECK (blk->kind == MEMCTX_GENERAL);
  CHECK (blk->nslots == 2);
  bool inside = false;
  for (void *old : g_gen_chunks)
    {
      inside = inside || memctx_block_of (old) == blk;
    }
  CHECK (inside);
  g_merged = c;
}

TEST_CASE ("C3 a late free of an address inside a merged GENERAL run is refused without reading the slot", "[contract]")
{
  backend ();
  REQUIRE (g_gen != nullptr);
  REQUIRE (g_merged != nullptr);
  const size_t merged_size = 100000;
  const MEMCTX_BLOCK *blk = memctx_block_of (g_merged);
  const size_t first = slot_of (blk);

  /* the old one-slot chunk whose slot is now the second slot of the merged run: its address lies in the new chunk */
  char *stale = nullptr;
  for (void *old : g_gen_chunks)
    {
      if (slot_of (old) == first + 1)
	{
	  stale = (char *) old;
	}
    }
  REQUIRE (stale != nullptr);
  REQUIRE ((stale > (char *) g_merged && stale < (char *) g_merged + merged_size));

  /* what the slot holds now is a value's: as a block header these bytes name a GENERAL block (kind 1) whose context
   * is at 0x0101010101010101 */
  memset (g_merged, 0x01, merged_size);
  CHECK (memctx_ptr_slot (stale) == MEMCTX_GENERAL);	/* a GENERAL slot that starts no run */
  CHECK (memctx_ptr_slot (g_merged) == (MEMCTX_GENERAL | MEMCTX_SLOT_HEAD));

  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed;
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, stale));
  CHECK_FALSE (memctx_free_checked (&tl_state, stale));
  memctx_free (stale);
  CHECK (memctx_realloc_ptr (stale, 64) == nullptr);
  CHECK (memctx_foreign_free_count () == refused + 3);
#if !defined (NDEBUG)
  CHECK (g_check_failed == checks + 3);
#else
  CHECK (g_check_failed == checks);
#endif
  bool intact = true;
  for (size_t i = 0; i < merged_size; i++)
    {
      intact = intact && ((unsigned char *) g_merged)[i] == 0x01;
    }
  CHECK (intact);

  /* the chunk itself is still its context's to free */
  CHECK (memctx_ptr_is_live (&tl_state, g_merged));
  CHECK (memctx_free_checked (&tl_state, g_merged));
  memctx_delete (g_gen);
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.live_contexts == 0);
  CHECK (tl_state.mem_allocated == 0);
}

TEST_CASE ("C4 a used-up range logs its refusals rarely and does not merge again for each", "[contract]")
{
  backend ();
  REQUIRE (memctx_hook_fresh_slots () == 0);
  /* C1 ran the range out (its loop's last request, then its two-slot row value when that was refused): each refusal
   * so far was offered to the log exactly at 1, 2, 4, ... */
  const INT64 before = memctx_hook_refusals ();
  REQUIRE (before >= 1);
  REQUIRE (!g_logged.empty ());
  CHECK (g_logged[0] == 1);
  for (INT64 n : g_logged)
    {
      CHECK ((n & (n - 1)) == 0);
    }

  /* a request no free run can serve, however they merge: a run longer than the 64 GENERAL slots the range has */
  MEMCTX *gen = memctx_create (nullptr, "gen4", MEMCTX_GENERAL, nullptr);
  REQUIRE (gen != nullptr);
  const size_t logged0 = g_logged.size ();
  /* C3 gave its GENERAL runs back: a merge is worth one try */
  CHECK (memctx_hook_general_dirty ());
  std::vector<void *> held;
  for (int i = 0; i < 40; i++)
    {
      /* 9 slots each: 64 GENERAL slots (one is gen4's own block) serve 7 of them, the rest are refused */
      void *c = memctx_alloc (gen, 9 * MEMCTX_SLOT_SIZE - 4096);
      if (c != nullptr)
	{
	  held.push_back (c);
	}
      else
	{
	  /* refused after a merge, or without one: either way none is pending now */
	  CHECK (!memctx_hook_general_dirty ());
	}
    }
  CHECK (held.size () >= 6);
  CHECK (held.size () <= 7);
  const INT64 refused = memctx_hook_refusals () - before;
  CHECK (refused == (INT64) (40 - held.size ()));
  /* 33 or 34 refusals crossed at most 6 powers of two (and at least 4 from any start under 4): never one line each */
  CHECK (g_logged.size () - logged0 <= 6);
  CHECK (g_logged.size () - logged0 >= 1);
  for (INT64 n : g_logged)
    {
      CHECK ((n & (n - 1)) == 0);
    }

  /* a ROW run back to the range changes nothing for GENERAL requests */
  MEMCTX *row = memctx_create (nullptr, "row4", MEMCTX_ROW, nullptr);
  if (row != nullptr)
    {
      memctx_delete (row);
      memctx_thread_trim (&tl_state);
      CHECK (!memctx_hook_general_dirty ());
    }
  /* a GENERAL run back: the next request that finds no run may merge again, and does */
  memctx_free (held.back ());
  held.pop_back ();
  memctx_thread_trim (&tl_state);
  CHECK (memctx_hook_general_dirty ());
  void *again = memctx_alloc (gen, 9 * MEMCTX_SLOT_SIZE - 4096);
  CHECK (again != nullptr);	/* the exact run that came back */
  CHECK (memctx_alloc (gen, 12 * MEMCTX_SLOT_SIZE) == nullptr);
  CHECK (!memctx_hook_general_dirty ());
  memctx_delete (gen);
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.live_contexts == 0);
}
