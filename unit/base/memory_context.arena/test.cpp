/*
 * CBRD-28848 (PR#9229 review: "a bump pointer mixes with the general db_private_free () path") -- closed arenas
 * (src/base/memory_context.c, memory_context.h).  A context is GENERAL (chunks, freed one by one) or ARENA: an
 * operator's own bump memory, which no general free or realloc may meet.  There is no other bump context: the row
 * window of a scan's data filter, whose values the engine freed late by design, is gone.
 *
 *   AR1 [contract] a closed arena (memctx_arena_create ()) is an ARENA context: it bumps (memctx_arena_alloc ()), its
 *       reset rewinds it (memctx_arena_reset ()), its delete takes everything (memctx_arena_delete ()).  Every address
 *       it bumps out lies in an ARENA segment (MEMCTX_PAGE_ARENA in its page) -- the first block of a root arena, the
 *       blocks it grows by, a block of its own for one large request -- and is nobody's to free or resize one by one
 *       (memctx_ptr_context () names no context for it)
 *   AR2 [contract] a free of a closed arena's pointer through the path db_private_free () takes
 *       (memctx_free_checked ()): nothing is done for it (the arena's bump pointer and the bytes stay), it is counted
 *       (memctx_foreign_free_count ()), and a debug build stops there (memctx_check_failed ()).  Settled by the
 *       page's state alone: the block is unreadable while the free runs (a root arena's MEMCTX lies in its first
 *       block), and a release build refuses every one of them -- no shortcut remembers an arena's address
 *   AR3 [contract] the refusal does not depend on what became of the block: a free after the arena's reset (the
 *       address bumped out again: the new bytes stay), after its delete (the block in the thread's cache), on another
 *       thread, and after another arena took the block is refused and counted the same way, nothing read
 *   AR4 [contract] a realloc of a closed arena's pointer (memctx_realloc_ptr (), memctx_realloc ()) is refused and
 *       counted in both builds -- NULL, the value and the arena untouched; a debug build stops
 *   AR5 [contract] a closed arena's large chunk (memctx_alloc_large (), memctx_calloc_large ()) is a block of a GENERAL
 *       segment, the chunk at its first byte, whose head says both MEMCTX_HEAD_LARGE and MEMCTX_HEAD_ARENA: it is
 *       the arena's memory all the same.  A free or a realloc of it through db_private_free ()'s path is refused and
 *       counted and the chunk stays (a debug build stops), with nothing of the block read; memctx_free_large () --
 *       its operator's own release -- and the arena's end are what let it go
 *   AR6 [contract] an ARENA segment's addresses stay ARENA: after the arena is gone and its blocks went to the pool,
 *       GENERAL contexts never get them, and a free of the old pointer is still refused by its page
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (a thread_local state),
 * memctx_check_failed () (counts and keeps the reason instead of asserting), memctx_debug_log_bypass () (no log).
 * Not covered: the debug assert of memctx_thread_switch () on a closed arena (an assert, not a seam).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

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

static const size_t KIB = 1024;
static const char *const FREE_REASON = "a free of a closed arena's pointer: it left its operator";
static const char *const REALLOC_REASON =
  "a realloc of a pointer its context released, of another thread's, or of a closed arena's";
static const char *const REALLOC_CTX_REASON =
  "a realloc of a pointer of an older epoch of its context, or of a closed arena's";

static void
backend ()
{
  /* enable, thread cache 256 KiB, bypass 1 MiB, no request context */
  static const MEMCTX_CONFIG config = { true, (size_t) 256 * KIB, (size_t) 1024 * KIB, false };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_is_enabled ());
}

/* whether an address lies in an ARENA segment: its page says so, nothing of the address is read */
static bool
is_arena_ptr (const void *p)
{
  const int page = memctx_ptr_page (p);
  return page != MEMCTX_PAGE_OUTSIDE && (page & MEMCTX_PAGE_ARENA) != 0;
}

/* the second word of the head of the held block an address lies in (the holder's to read) */
static uintptr_t
head_word (const void *p)
{
  MEMCTX_UNIT *unit = memctx_unit_of (p);
  REQUIRE (unit != nullptr);
  const int page = memctx_unit_page (unit, p);
  REQUIRE (MEMCTX_PAGE_IS_HELD (page));
  return (uintptr_t) memctx_unit_head (unit, p, page)->ctx;
}

static char *
block_start (const void *p)
{
  MEMCTX_UNIT *unit = memctx_unit_of (p);
  const int page = memctx_unit_page (unit, p);
  MEMCTX_HEAD *head = memctx_unit_head (unit, p, page);
  return (char *) (unit->base + ((uintptr_t) (head - unit->head) << (MEMCTX_PAGE_SHIFT + 1)));
}

static void
clean_thread ()
{
  REQUIRE (tl_state.live_contexts == 0);
  REQUIRE (tl_state.mem_allocated == 0);
}

/* a refusal was counted n times since `refused`, and a debug build stopped at each */
#if !defined (NDEBUG)
#define CHECK_REFUSED(refused, checks, n, reason) \
  do { \
    CHECK (memctx_foreign_free_count () == (refused) + (n)); \
    CHECK (g_check_failed.load () == (checks) + (n)); \
    CHECK (g_last_check == (reason)); \
  } while (0)
#else
#define CHECK_REFUSED(refused, checks, n, reason) \
  do { \
    CHECK (memctx_foreign_free_count () == (refused) + (n)); \
    CHECK (g_check_failed.load () == (checks)); \
  } while (0)
#endif

TEST_CASE ("AR1 a closed arena is an ARENA context: its addresses say so, and are nobody's to free", "[contract]")
{
  backend ();
  MEMCTX *root = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (root != nullptr);

  /* under a parent (how the operators make theirs), and a root of its own */
  MEMCTX *arena = memctx_arena_create (root, "arena", nullptr);
  MEMCTX *lone = memctx_arena_create (nullptr, "lone", nullptr);
  REQUIRE ((arena != nullptr && lone != nullptr));
  CHECK (arena->kind == MEMCTX_ARENA);
  CHECK (lone->kind == MEMCTX_ARENA);
  CHECK (root->kind == MEMCTX_GENERAL);
  /* the root arena's first block was attached when it was made: an ARENA segment's from its first block on */
  CHECK (is_arena_ptr (lone));
  CHECK (head_word (lone) == (uintptr_t) lone);
  /* an arena under a parent keeps its MEMCTX with the parent, a GENERAL chunk */
  CHECK_FALSE (is_arena_ptr (arena));

  /* a bump: the next allocation follows the last, 16 byte aligned, no header between */
  char *a = (char *) memctx_arena_alloc (arena, 40);
  char *b = (char *) memctx_arena_alloc (arena, 8);
  REQUIRE ((a != nullptr && b != nullptr));
  CHECK (b == a + 48);
  CHECK (is_arena_ptr (a));
  CHECK (head_word (a) == (uintptr_t) arena);	/* no bit beside the context: the page says what the block is */
  /* nobody's to free or resize one by one */
  CHECK (memctx_ptr_context (&tl_state, a) == nullptr);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, a));

  /* the blocks it grows by, and a block of its own for one request (above MEMCTX_ARENA_MAX_BUMP) */
  char *grown = nullptr;
  for (int i = 0; i < 40; i++)
    {
      grown = (char *) memctx_arena_alloc (arena, 1000);
      REQUIRE (grown != nullptr);
    }
  CHECK (block_start (grown) != block_start (a));
  CHECK (is_arena_ptr (grown));
  CHECK (head_word (grown) == (uintptr_t) arena);
  char *own = (char *) memctx_arena_alloc (arena, 100 * KIB);
  REQUIRE (own != nullptr);
  CHECK (is_arena_ptr (own));
  CHECK (is_arena_ptr (own + 100 * KIB - 1));
  CHECK (block_start (own) != block_start (grown));
  CHECK (head_word (own) == (uintptr_t) arena);
  CHECK (memctx_ptr_context (&tl_state, own) == nullptr);

  /* a GENERAL context's chunk is the other kind */
  char *g = (char *) memctx_alloc (root, 40);
  REQUIRE (g != nullptr);
  CHECK_FALSE (is_arena_ptr (g));
  CHECK (memctx_ptr_context (&tl_state, g) == root);

  /* the reset rewinds to the first block; the delete takes the arena */
  memctx_arena_reset (arena);
  char *again = (char *) memctx_arena_alloc (arena, 40);
  CHECK (again == a);
  const int live = tl_state.live_contexts;
  memctx_arena_delete (arena);
  CHECK (tl_state.live_contexts == live - 1);
  memctx_arena_delete (nullptr);	/* nothing */
  memctx_arena_delete (lone);
  memctx_delete (root);
  clean_thread ();
}

TEST_CASE ("AR2 a free of a closed arena's pointer is refused and counted; a debug build stops", "[contract]")
{
  backend ();
  /* a root arena: its MEMCTX lies in its own first block */
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  char *p = (char *) memctx_arena_alloc (arena, 64);
  REQUIRE (p != nullptr);
  memset (p, 0x5a, 64);
  char *bump = arena->bump_ptr;
  char *blk = block_start (p);
  REQUIRE (blk == block_start (arena));

  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();
  /* nothing of the block is read: its pages are unreadable while the free runs */
  REQUIRE (mprotect (blk, 8 * KIB, PROT_NONE) == 0);
  const int routed = memctx_free_routed (&tl_state, p);	/* the inline path of a release build */
  const bool freed = memctx_free_checked (&tl_state, p);
  REQUIRE (mprotect (blk, 8 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK (routed == 0);		/* the backend's address: not the private heap's to free */
  CHECK_FALSE (freed);
  CHECK_REFUSED (refused, checks, 2, FREE_REASON);
  /* nothing was done to the arena or the value */
  CHECK (arena->bump_ptr == bump);
  CHECK ((unsigned char) p[0] == 0x5a);
  CHECK ((unsigned char) p[63] == 0x5a);
  CHECK (memctx_arena_alloc (arena, 64) == bump);

  /* told every time: nothing remembers an arena's address as one to let pass */
  CHECK_FALSE (memctx_free_checked (&tl_state, p));
  CHECK_FALSE (memctx_free_checked (&tl_state, p));
  /* the plain free (memctx_free ()) takes the same path; an address inside a value as well */
  memctx_free (p + 16);
  CHECK_REFUSED (refused, checks, 5, FREE_REASON);

  /* a request in a block of its own, and one in a block the arena grew by */
  char *own = (char *) memctx_arena_alloc (arena, 100 * KIB);
  REQUIRE (own != nullptr);
  char *own_blk = block_start (own);
  CHECK_FALSE (memctx_free_checked (&tl_state, own));
  CHECK_FALSE (memctx_free_checked (&tl_state, own + 50 * KIB));
  CHECK_REFUSED (refused, checks, 7, FREE_REASON);
  CHECK (block_start (own) == own_blk);	/* still held: the block did not go back */
  CHECK (head_word (own) == (uintptr_t) arena);

  memctx_arena_delete (arena);
  clean_thread ();
}

TEST_CASE ("AR3 the refusal does not depend on what became of the block", "[contract]")
{
  backend ();
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();

  /* after the arena's reset: the address is bumped out again, and the late free leaves the new bytes alone */
  char *v1 = (char *) memctx_arena_alloc (arena, 48);
  REQUIRE (v1 != nullptr);
  memset (v1, 0x11, 48);
  memctx_arena_reset (arena);
  char *v2 = (char *) memctx_arena_alloc (arena, 48);
  REQUIRE (v2 == v1);
  memset (v2, 0x22, 48);
  char *bump = arena->bump_ptr;
  CHECK_FALSE (memctx_free_checked (&tl_state, v1));
  CHECK (arena->bump_ptr == bump);
  CHECK ((unsigned char) v2[0] == 0x22);
  CHECK ((unsigned char) v2[47] == 0x22);
  CHECK (memctx_arena_alloc (arena, 48) == v2 + 48);	/* the live entry was not given out again */
  CHECK_REFUSED (refused, checks, 1, FREE_REASON);

  /* on another thread: its page says ARENA to every thread -- nothing of the block, the head or the context is
   * read */
  char *blk = block_start (v2);
  REQUIRE (mprotect (blk, 8 * KIB, PROT_NONE) == 0);
  bool freed = true;
  std::thread other ([&] ()
  {
    freed = memctx_free_checked (&tl_state, v2);
  });
  other.join ();
  REQUIRE (mprotect (blk, 8 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK_FALSE (freed);
  CHECK ((unsigned char) v2[0] == 0x22);
  CHECK_REFUSED (refused, checks, 2, FREE_REASON);

  /* the arena is gone: its block waits in the thread's cache, nobody's */
  memctx_arena_delete (arena);
  CHECK (is_arena_ptr (v2));
  CHECK (memctx_ptr_context (&tl_state, v2) == nullptr);
  REQUIRE (mprotect (blk, 8 * KIB, PROT_NONE) == 0);
  freed = memctx_free_checked (&tl_state, v2);
  REQUIRE (mprotect (blk, 8 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK_FALSE (freed);
  CHECK_REFUSED (refused, checks, 3, FREE_REASON);

  /* another arena takes the block next: a free of the old pointer is no free of the new arena's memory */
  MEMCTX *next = memctx_arena_create (nullptr, "next", nullptr);
  REQUIRE (next != nullptr);
  char *n1 = (char *) memctx_arena_alloc (next, 48);
  REQUIRE (n1 != nullptr);
  memset (n1, 0x33, 48);
  bump = next->bump_ptr;
  CHECK_FALSE (memctx_free_checked (&tl_state, v2));
  CHECK (next->bump_ptr == bump);
  CHECK ((unsigned char) n1[0] == 0x33);
  CHECK_REFUSED (refused, checks, 4, FREE_REASON);
  memctx_arena_delete (next);
  clean_thread ();
}

TEST_CASE ("AR4 a realloc of a closed arena's pointer is refused and counted", "[contract]")
{
  backend ();
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  char *p = (char *) memctx_arena_alloc (arena, 64);
  REQUIRE (p != nullptr);
  memset (p, 0x33, 64);
  char *bump = arena->bump_ptr;
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();

  /* the latest allocation, to grow and to shrink: no build resizes it */
  CHECK (memctx_realloc_ptr (p, 128) == nullptr);
  CHECK (memctx_realloc_ptr (p, 16) == nullptr);
  CHECK_REFUSED (refused, checks, 2, REALLOC_REASON);
  CHECK (memctx_realloc (arena, p, 128) == nullptr);
  CHECK_REFUSED (refused, checks, 3, REALLOC_CTX_REASON);
  CHECK (arena->bump_ptr == bump);
  CHECK ((unsigned char) p[0] == 0x33);
  CHECK ((unsigned char) p[63] == 0x33);

  /* a request in a block of its own */
  char *own = (char *) memctx_arena_alloc (arena, 100 * KIB);
  REQUIRE (own != nullptr);
  const size_t held = memctx_mem_allocated (arena, false);
  CHECK (memctx_realloc_ptr (own, 200 * KIB) == nullptr);
  CHECK_REFUSED (refused, checks, 4, REALLOC_REASON);
  CHECK (memctx_mem_allocated (arena, false) == held);

  /* a NULL pointer is an allocation, as ever */
  char *fresh = (char *) memctx_realloc (arena, nullptr, 32);
  CHECK (fresh != nullptr);
  CHECK (is_arena_ptr (fresh));
  CHECK_REFUSED (refused, checks, 4, REALLOC_REASON);

  memctx_arena_delete (arena);
  clean_thread ();
}

TEST_CASE ("AR5 a closed arena's large chunk is the arena's, though it lies in a GENERAL segment", "[contract]")
{
  backend ();
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  const size_t held0 = memctx_mem_allocated (arena, false);
  const size_t MIB = 1024 * KIB;

  char *big = (char *) memctx_alloc_large (arena, 200 * KIB);
  char *huge = (char *) memctx_calloc_large (arena, 3 * MIB);
  REQUIRE ((big != nullptr && huge != nullptr));
  memset (big, 0x6b, 200 * KIB);
  /* a block of a GENERAL segment (256 KiB; a segment of 3 MiB), the chunk at its first byte; its head names the
   * arena and says both what the block is and whose */
  CHECK_FALSE (is_arena_ptr (big));
  CHECK_FALSE (is_arena_ptr (huge));
  CHECK (big == block_start (big));
  CHECK ((head_word (big) & MEMCTX_HEAD_BITS) == (MEMCTX_HEAD_LARGE | MEMCTX_HEAD_ARENA));
  CHECK ((head_word (huge) & MEMCTX_HEAD_BITS) == (MEMCTX_HEAD_LARGE | MEMCTX_HEAD_ARENA));
  CHECK ((MEMCTX *) (head_word (big) & ~MEMCTX_HEAD_BITS) == arena);
  CHECK (memctx_mem_allocated (arena, false) == held0 + 256 * KIB + 3 * MIB);
  /* nobody's to free or resize one by one, as the arena's bump memory */
  CHECK (memctx_ptr_context (&tl_state, big) == nullptr);
  CHECK (memctx_ptr_context (&tl_state, huge) == nullptr);

  /* a GENERAL context's large chunk has the one bit, and is its context's to free */
  MEMCTX *general = memctx_create (nullptr, "general", MEMCTX_GENERAL, nullptr);
  REQUIRE (general != nullptr);
  char *gbig = (char *) memctx_alloc_large (general, 200 * KIB);
  REQUIRE (gbig != nullptr);
  CHECK ((head_word (gbig) & MEMCTX_HEAD_BITS) == MEMCTX_HEAD_LARGE);
  CHECK (memctx_ptr_context (&tl_state, gbig) == general);

  /* a free that comes the way db_private_free () sends it: refused and counted, the chunk stays -- and nothing of
   * the block is read (its pages are unreadable while the frees run) */
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();
  REQUIRE (mprotect (big, 256 * KIB, PROT_NONE) == 0);
  const int routed = memctx_free_routed (&tl_state, big);	/* the inline path of a release build */
  const bool freed = memctx_free_checked (&tl_state, big);
  REQUIRE (mprotect (big, 256 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK (routed == 0);
  CHECK_FALSE (freed);
  CHECK_FALSE (memctx_free_checked (&tl_state, huge));
  memctx_free (big);
  CHECK_REFUSED (refused, checks, 4, FREE_REASON);
  CHECK ((MEMCTX *) (head_word (big) & ~MEMCTX_HEAD_BITS) == arena);	/* still held by the arena */
  CHECK ((unsigned char) big[0] == 0x6b);
  CHECK ((unsigned char) big[200 * KIB - 1] == 0x6b);
  CHECK (memctx_mem_allocated (arena, false) == held0 + 256 * KIB + 3 * MIB);

  /* a realloc, whether the new size fits the block or not: refused and counted, the chunk stays */
  CHECK (memctx_realloc_ptr (big, 250 * KIB) == nullptr);
  CHECK (memctx_realloc_ptr (big, 300 * KIB) == nullptr);
  CHECK_REFUSED (refused, checks, 6, REALLOC_REASON);
  CHECK ((unsigned char) big[0] == 0x6b);
  CHECK (memctx_mem_allocated (arena, false) == held0 + 256 * KIB + 3 * MIB);

  /* its operator's own release (the GROUP BY merge table's slots): no check fails, nothing is counted */
  const uint64_t refused2 = memctx_foreign_free_count ();
  const int checks2 = g_check_failed.load ();
  const size_t held1 = memctx_mem_allocated (arena, false);
  memctx_free_large (big);
  CHECK (memctx_mem_allocated (arena, false) == held1 - 256 * KIB);
  CHECK (memctx_foreign_free_count () == refused2);
  CHECK (g_check_failed.load () == checks2);

  /* what is left goes with the arena */
  memctx_arena_delete (arena);
  CHECK (tl_state.mem_allocated == memctx_mem_allocated (general, false));
  memctx_free (gbig);
  memctx_delete (general);
  clean_thread ();
}

TEST_CASE ("AR6 an ARENA segment's addresses stay ARENA", "[contract]")
{
  backend ();
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  /* blocks of 8 KiB to 512 KiB, more than the thread's cache keeps (256 KiB): some go to the pool at the delete */
  std::vector<char *> ptrs;
  for (int i = 0; i < 900; i++)
    {
      char *p = (char *) memctx_arena_alloc (arena, 1000);
      REQUIRE (p != nullptr);
      ptrs.push_back (p);
    }
  memctx_arena_delete (arena);
  /* and the thread's cache to the pool too */
  memctx_thread_final (&tl_state);
  for (char *p : ptrs)
    {
      REQUIRE (is_arena_ptr (p));
    }

  /* GENERAL contexts taking as much never get an ARENA address */
  MEMCTX *general = memctx_create (nullptr, "general", MEMCTX_GENERAL, nullptr);
  REQUIRE (general != nullptr);
  for (int i = 0; i < 900; i++)
    {
      char *g = (char *) memctx_alloc (general, 1000);
      REQUIRE (g != nullptr);
      REQUIRE_FALSE (is_arena_ptr (g));
    }
  /* the old pointers are refused by their pages still, whatever holds the memory now */
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();
  CHECK_FALSE (memctx_free_checked (&tl_state, ptrs.front ()));
  CHECK_FALSE (memctx_free_checked (&tl_state, ptrs.back ()));
  CHECK_REFUSED (refused, checks, 2, FREE_REASON);
  memctx_delete (general);
  clean_thread ();
}
