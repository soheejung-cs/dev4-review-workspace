/*
 * CBRD-28848 -- a late free stays harmless when blocks merge (src/base/memory_context.c, server).
 *
 * History: the first backend kept blocks in 64 KiB slots with their header inside, and merged free runs only when the
 * address range ran out.  A slot that had started a run then became the inside of a longer one, its "header" some
 * later value's bytes: a late free of a bump pointer read them (found by the TLA+ model tla/base/memctx, D1 -- such
 * runs were then never merged), and so did a late free of a GENERAL chunk (PR#9229 review, r4924474585 -- the slot
 * states closed it).  The redesigned backend merges every block with its buddy the moment it goes back, ARENA
 * blocks included, and needs no rule against it: what a block is, is written outside it (tla/base/memctx_buddy).
 *
 *   C1  [contract] ARENA blocks merge like any others, and a free of an old arena pointer is refused by its page
 *       whatever lies there now: an arena's blocks (8 KiB .. 1 MiB) all given back, a request of 600,000 bytes of
 *       the next arena then lies over the old addresses; filled with 0x01 bytes, a free of every old address is
 *       refused and counted (a debug build stops at each), nothing is read, and the new bytes are unchanged
 *   C2  [contract] GENERAL blocks merge at their release: 64 blocks of 32 KiB given back leave no free block of that
 *       order where they were, and a chunk of 100,000 bytes (128 KiB) lies over old chunks' addresses
 *   C3  [contract] (PR#9229 review, r4924474585) a late free, a liveness test and a realloc of an old chunk's address
 *       inside that new chunk -- whose bytes, 0x01 everywhere, the first backend read as a block header naming a
 *       context at 0x0101... -- are settled by the page's state and the block's head: refused, counted, the new
 *       chunk's bytes unchanged; the new chunk itself is still its context's to free
 *   C4  [contract] (PR#9229 self review G2-04) when the system gives no segment a request is refused (the caller
 *       takes the private heap) and the error log gets a line at the first refusal and at each power of two of their
 *       count, release builds too; once the system gives again, so does the context
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (thread_local state),
 * memctx_check_failed () (counts), memctx_debug_log_bypass () (no log), memctx_log_refusal () (records its
 * arguments instead of writing the error log), memctx_os_map () (the system's mmap aligned to 1 MiB, or NULL while a
 * case has the system refuse).  Thread cache 0: every released block goes to the pool at once.
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <sys/mman.h>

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

/* the pool's refusals as the error log would get them */
static std::vector<INT64> g_logged;

void
memctx_log_refusal (INT64 n, uint32_t, int)
{
  g_logged.push_back (n);
}

static bool g_refuse_segments = false;

char *
memctx_os_map (size_t bytes)
{
  const size_t unit = (size_t) 1 << 20;
  if (g_refuse_segments)
    {
      return nullptr;
    }
  char *raw = (char *) mmap (nullptr, bytes + unit, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
			     -1, 0);
  if (raw == (char *) MAP_FAILED)
    {
      return nullptr;
    }
  char *base = (char *) (((uintptr_t) raw + unit - 1) & ~(uintptr_t) (unit - 1));
  if (base > raw)
    {
      munmap (raw, (size_t) (base - raw));
    }
  if (base + bytes < raw + bytes + unit)
    {
      munmap (base + bytes, (size_t) ((raw + bytes + unit) - (base + bytes)));
    }
  return base;
}

/* ---- hooks (hooks.cpp, appended to the TU) ---- */
INT64 memctx_hook_refusals (void);
int memctx_hook_free_blocks (int kind, int order);

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, 0, (size_t) 1 << 20 };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
}

static bool
all_ones (const unsigned char *p, size_t n)
{
  for (size_t i = 0; i < n; i++)
    {
      if (p[i] != 0x01)
	{
	  return false;
	}
    }
  return true;
}

static MEMCTX *g_gen;
static std::vector<char *> g_gen_chunks;
static unsigned char *g_merged;	/* C2's chunk over old chunks, kept for C3 */
static char *g_stale;		/* an old chunk's address inside it */
static const size_t MERGED_SIZE = 100000;

TEST_CASE ("C1 ARENA blocks merge, and a free of an old arena pointer is refused by its page", "[contract]")
{
  backend ();
  g_check_failed = 0;

  MEMCTX *arena = memctx_create (nullptr, "arena", MEMCTX_ARENA, nullptr);
  REQUIRE (arena != nullptr);
  std::vector<char *> olds;
  while (memctx_mem_allocated (arena, false) < ((size_t) 4 << 20))
    {
      char *v = (char *) memctx_alloc (arena, 16000);
      REQUIRE (v != nullptr);
      memcpy (v, "old arena data", 15);
      olds.push_back (v);
    }
  REQUIRE (olds.size () > 200);
  /* every block back to the pool (thread cache 0), each merging with its buddy on the way */
  memctx_delete (arena);
  CHECK (tl_state.cached_bytes == 0);
  for (int o = 1; o < MEMCTX_MAX_ORDER; o++)
    {
      INFO ("order " << o);
      CHECK (memctx_hook_free_blocks (MEMCTX_ARENA, o) == 0);	/* all merged up to whole units */
    }

  /* requests above a block: each a 1 MiB block of its own, which lies where merged smaller ones were */
  arena = memctx_create (nullptr, "arena2", MEMCTX_ARENA, nullptr);
  REQUIRE (arena != nullptr);
  const size_t big_size = 600000;
  std::vector<unsigned char *> bigs;
  size_t covered = 0;
  for (int i = 0; i < 8; i++)
    {
      unsigned char *big = (unsigned char *) memctx_alloc (arena, big_size);
      REQUIRE (big != nullptr);
      memset (big, 0x01, big_size);	/* the first backend read a header naming GENERAL from these bytes */
      bigs.push_back (big);
      for (char *v:olds)
	{
	  covered += ((unsigned char *) v > big && (unsigned char *) v < big + big_size);
	}
    }
  CHECK (covered > 0);

  /* every old address: its page still says ARENA, and its free is refused and counted -- nothing of the memory is
   * read, so nothing of what lies there now is taken for a chunk */
  const uint64_t refused = memctx_foreign_free_count ();
  int bad = 0;
  for (char *v:olds)
    {
      const int page = memctx_ptr_page (v);

      if (page == MEMCTX_PAGE_OUTSIDE || (page & MEMCTX_PAGE_ARENA) == 0)
	{
	  bad++;
	  continue;
	}
      memctx_free (v);
      CHECK_FALSE (memctx_free_checked (&tl_state, v));
    }
  CHECK (bad == 0);
  CHECK (memctx_foreign_free_count () == refused + 2 * olds.size ());
#if !defined (NDEBUG)
  CHECK (g_check_failed == (int) (2 * olds.size ()));
  CHECK (g_last_check == "a free of a closed arena's pointer: it left its operator");
#else
  CHECK (g_check_failed == 0);
#endif
  g_check_failed = 0;
  for (unsigned char *big:bigs)
    {
      CHECK (all_ones (big, big_size));
    }
  memctx_delete (arena);
}

TEST_CASE ("C2 GENERAL blocks merge at their release", "[contract]")
{
  backend ();
  g_gen = memctx_create (nullptr, "gen", MEMCTX_GENERAL, nullptr);
  REQUIRE (g_gen != nullptr);
  /* 64 large chunks, a 32 KiB block each */
  for (int i = 0; i < 64; i++)
    {
      char *c = (char *) memctx_alloc (g_gen, 20000);
      REQUIRE (c != nullptr);
      memcpy (c, "old chunk", 10);
      g_gen_chunks.push_back (c);
    }
  CHECK (memctx_mem_allocated (g_gen, false) == 8192 + 64 * MEMCTX_ORDER_BYTES (3));
  const int free3 = memctx_hook_free_blocks (MEMCTX_GENERAL, 3);
  for (char *c:g_gen_chunks)
    {
      memctx_free (c);
    }
  CHECK (memctx_mem_allocated (g_gen, false) == 8192);
  /* 64 blocks went back and at most one more free block of their order is left: the others merged */
  CHECK (memctx_hook_free_blocks (MEMCTX_GENERAL, 3) <= free3 + 1);

  /* chunks of 128 KiB until one lies over an old chunk that did not start where it starts */
  for (int i = 0; i < 64 && g_stale == nullptr; i++)
    {
      unsigned char *c = (unsigned char *) memctx_alloc (g_gen, MERGED_SIZE);
      REQUIRE (c != nullptr);
      for (char *old:g_gen_chunks)
	{
	  if ((unsigned char *) old > c + 4096 && (unsigned char *) old < c + MERGED_SIZE)
	    {
	      g_merged = c;
	      g_stale = old;
	    }
	}
    }
  REQUIRE (g_stale != nullptr);
  CHECK ((memctx_ptr_page (g_merged) & MEMCTX_PAGE_ORDER_MASK) == 5);
}

TEST_CASE ("C3 a late free of an address inside a merged GENERAL block is refused without reading it", "[contract]")
{
  backend ();
  REQUIRE (g_gen != nullptr);
  REQUIRE (g_stale != nullptr);

  /* what the old chunk's place holds now is a value's: as a block header these bytes named a GENERAL block (kind 1)
   * whose context is at 0x0101010101010101 */
  memset (g_merged, 0x01, MERGED_SIZE);
  /* an inner page of a held block: its head is the new chunk's block, which the thread does hold -- so the free goes
   * on to the chunk's epoch, 0x01010101, which is no epoch of the context */
  CHECK ((memctx_ptr_page (g_stale) & MEMCTX_PAGE_STATE_MASK) == MEMCTX_PAGE_INNER);
  CHECK ((memctx_ptr_page (g_merged) & MEMCTX_PAGE_STATE_MASK) == MEMCTX_PAGE_HEAD);

  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed;
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, g_stale));
  CHECK_FALSE (memctx_free_checked (&tl_state, g_stale));
  memctx_free (g_stale);
  CHECK (memctx_realloc_ptr (g_stale, 64) == nullptr);
  CHECK (memctx_foreign_free_count () == refused + 3);
#if !defined (NDEBUG)
  CHECK (g_check_failed == checks + 3);
#else
  CHECK (g_check_failed == checks);
#endif
  CHECK (all_ones (g_merged, MERGED_SIZE));

  /* the chunk itself is still its context's to free, and its block goes back at once */
  const size_t held = memctx_mem_allocated (g_gen, false);
  CHECK (memctx_ptr_is_live (&tl_state, g_merged));
  CHECK (memctx_free_checked (&tl_state, g_merged));
  CHECK (memctx_mem_allocated (g_gen, false) == held - MEMCTX_ORDER_BYTES (5));
  /* gone to the pool: the same address is no chunk any more */
  const uint64_t refused2 = memctx_foreign_free_count ();
  CHECK_FALSE (memctx_free_checked (&tl_state, g_merged));
  CHECK (memctx_foreign_free_count () == refused2 + 1);
  memctx_delete (g_gen);
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.live_contexts == 0);
  CHECK (tl_state.mem_allocated == 0);
}

TEST_CASE ("C4 a system that gives no segment: refusals logged rarely, served again when it gives", "[contract]")
{
  backend ();
  MEMCTX *gen = memctx_create (nullptr, "gen4", MEMCTX_GENERAL, nullptr);
  REQUIRE (gen != nullptr);
  const INT64 before = memctx_hook_refusals ();
  const size_t logged0 = g_logged.size ();
  const int checks = g_check_failed;
  REQUIRE (before == 0);

  /* the pool is used up first: 1 MiB chunks' worth of blocks until none is left, then 40 more requests */
  g_refuse_segments = true;
  std::vector<void *> held;
  int refused = 0;
  while (refused < 40)
    {
      void *c = memctx_alloc (gen, 600000);
      if (c != nullptr)
	{
	  REQUIRE (refused == 0);	/* a refusal does not come and go */
	  held.push_back (c);
	}
      else
	{
	  refused++;
	}
    }
  CHECK (memctx_hook_refusals () - before == 40);
  /* 40 refusals: lines at 1, 2, 4, 8, 16, 32 -- never one each */
  REQUIRE (g_logged.size () - logged0 == 6);
  for (size_t i = 0; i < 6; i++)
    {
      CHECK (g_logged[logged0 + i] == ((INT64) 1 << i));
    }
  /* a request that needs no block is served as ever */
  CHECK (memctx_alloc (gen, 100) != nullptr);	/* the context's own first block has room */
  CHECK (g_check_failed == checks);

  /* the system gives again: so does the context, at once */
  g_refuse_segments = false;
  void *c = memctx_alloc (gen, 600000);
  CHECK (c != nullptr);
  CHECK (memctx_hook_refusals () - before == 40);
  memctx_delete (gen);
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.live_contexts == 0);
  CHECK (tl_state.mem_allocated == 0);
}
