/*
 * CBRD-28848 redesign, step 2 (PR#9229 review: "a bump pointer mixes with the general db_private_free () path") --
 * the two things a ROW context is: an operator's closed arena, whose pointers no general free or realloc may meet, and
 * a scan's row window, whose pointers the engine frees late by design (src/base/memory_context.c, memory_context.h).
 *
 *   AR1 [contract] a closed arena (memctx_arena_create ()) is a ROW context with MEMCTX_FLAG_CLOSED: it bumps
 *       (memctx_arena_alloc ()), its reset rewinds it (memctx_arena_reset ()), its delete takes everything
 *       (memctx_arena_delete ()); the head of every block it holds says so (MEMCTX_HEAD_CLOSED) -- the first block of
 *       a root arena, the blocks it grows by, a value's block of its own -- and the head of a row window's block
 *       does not
 *   AR2 [contract] a free of a closed arena's pointer through the path db_private_free () takes
 *       (memctx_free_checked ()): nothing is done for it (the arena's bump pointer and the bytes stay), it is counted
 *       (memctx_foreign_free_count ()), and a debug build stops there (memctx_check_failed ()).  Settled by the
 *       tables alone: the block is unreadable while the free runs (a root arena's MEMCTX lies in its first block)
 *   AR3 [contract] a row window's pointer (a ROW context that is not closed, what scan_memctx_start () makes): a
 *       free while it is live, after the window's reset -- its address carved again for the next row's value, which
 *       stays intact -- and after the window's delete does nothing, counts nothing and fails no check, in a debug
 *       build too (which asks the tables about every address now)
 *   AR4 [contract] why a row window cannot be a GENERAL context: there the late free of the previous row's value,
 *       whose address the reset handed out again in the new epoch, frees the chunk carved there now -- the next
 *       request gets the live value's address
 *   AR5 [contract] a realloc of a closed arena's pointer: a debug build stops (NULL, the value untouched); a release
 *       build resizes it as a ROW value, as before
 *   AR6 [contract] what the check does not judge: a pointer of an arena that was deleted (its block is nobody's:
 *       in the thread's cache) and an arena's pointer freed on another thread (the head names another thread: its
 *       context is not read) pass as a row value's free does -- nothing done, nothing counted, no check failed
 *   AR7 [contract] a closed arena's large chunk (memctx_alloc_large (), memctx_calloc_large ()) is a block of a GENERAL
 *       segment, the chunk at its first byte, whose head says both MEMCTX_HEAD_LARGE and MEMCTX_HEAD_CLOSED: it is
 *       the arena's memory all the same.  A free of it through db_private_free ()'s path is refused and counted and
 *       the chunk stays (a debug build stops), with nothing of the block read; a realloc stops a debug build, and in
 *       a release build never lets the arena's block go; memctx_free_large () -- its operator's own release -- and
 *       the arena's end are what let it go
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
static const char *const REALLOC_REASON = "a realloc of a closed arena's pointer: it left its operator";

static void
backend ()
{
  /* enable, thread cache 256 KiB, bypass 1 MiB, no request context */
  static const MEMCTX_CONFIG config = { true, (size_t) 256 * KIB, (size_t) 1024 * KIB, false };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_is_enabled ());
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

TEST_CASE ("AR1 a closed arena is a ROW context that says so in the head of every block", "[contract]")
{
  backend ();
  MEMCTX *root = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (root != nullptr);

  /* under a parent (how the operators make theirs), and a root of its own */
  MEMCTX *arena = memctx_arena_create (root, "arena", nullptr);
  MEMCTX *lone = memctx_arena_create (nullptr, "lone", nullptr);
  REQUIRE ((arena != nullptr && lone != nullptr));
  CHECK (arena->kind == MEMCTX_ROW);
  CHECK ((arena->flags & MEMCTX_FLAG_CLOSED) != 0);
  CHECK ((lone->flags & MEMCTX_FLAG_CLOSED) != 0);
  CHECK ((root->flags & MEMCTX_FLAG_CLOSED) == 0);
  /* the root arena's first block was attached when it was made: closed from its first block on */
  CHECK ((head_word (lone) & MEMCTX_HEAD_CLOSED) != 0);

  /* a bump: the next allocation follows the last, 16 byte aligned, no header between */
  char *a = (char *) memctx_arena_alloc (arena, 40);
  char *b = (char *) memctx_arena_alloc (arena, 8);
  REQUIRE ((a != nullptr && b != nullptr));
  CHECK (b == a + 48);
  CHECK (memctx_is_row_ptr (a));
  CHECK (memctx_ptr_context (&tl_state, a) == arena);
  CHECK ((head_word (a) & MEMCTX_HEAD_CLOSED) != 0);
  CHECK ((head_word (a) & MEMCTX_HEAD_LARGE) == 0);

  /* the blocks it grows by, and a value's block of its own (above MEMCTX_ROW_MAX_BUMP) */
  char *grown = nullptr;
  for (int i = 0; i < 40; i++)
    {
      grown = (char *) memctx_arena_alloc (arena, 1000);
      REQUIRE (grown != nullptr);
    }
  CHECK (block_start (grown) != block_start (a));
  CHECK ((head_word (grown) & MEMCTX_HEAD_CLOSED) != 0);
  char *own = (char *) memctx_arena_alloc (arena, 100 * KIB);
  REQUIRE (own != nullptr);
  CHECK (head_word (own) == ((uintptr_t) arena | MEMCTX_HEAD_CLOSED | MEMCTX_HEAD_LARGE));
  CHECK (memctx_ptr_context (&tl_state, own) == arena);	/* the bits are not the context's address */

  /* a row window's block is not marked */
  MEMCTX *window = memctx_create (root, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (window != nullptr);
  char *w = (char *) memctx_alloc (window, 40);
  REQUIRE (w != nullptr);
  CHECK ((window->flags & MEMCTX_FLAG_CLOSED) == 0);
  CHECK (head_word (w) == (uintptr_t) window);

  /* the reset rewinds to the first block; the delete takes the arena */
  memctx_arena_reset (arena);
  char *again = (char *) memctx_arena_alloc (arena, 40);
  CHECK (again == a);
  CHECK ((head_word (again) & MEMCTX_HEAD_CLOSED) != 0);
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
  /* the thread's last free of a ROW address lay nowhere: the free comes to the tables in a release build too */
  tl_state.row_base = 0;

  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();
  /* nothing of the block is read: its pages are unreadable while the free runs */
  REQUIRE (mprotect (blk, 8 * KIB, PROT_NONE) == 0);
  const bool freed = memctx_free_checked (&tl_state, p);
  REQUIRE (mprotect (blk, 8 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK_FALSE (freed);
  CHECK (memctx_foreign_free_count () == refused + 1);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks + 1);
  CHECK (g_last_check == FREE_REASON);
#else
  CHECK (g_check_failed.load () == checks);
#endif
  /* nothing was done to the arena or the value */
  CHECK (arena->bump_ptr == bump);
  CHECK ((unsigned char) p[0] == 0x5a);
  CHECK ((unsigned char) p[63] == 0x5a);
  CHECK (memctx_arena_alloc (arena, 64) == bump);

  /* told again: the arena's address is not remembered as a row value's */
  CHECK_FALSE (memctx_free_checked (&tl_state, p));
  CHECK (memctx_foreign_free_count () == refused + 2);
  /* the plain free (memctx_free ()) takes the same path */
  memctx_free (p + 16);
  CHECK (memctx_foreign_free_count () == refused + 3);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks + 3);
#endif

  /* a value in a block of its own, and one in a block the arena grew by */
  char *own = (char *) memctx_arena_alloc (arena, 100 * KIB);
  REQUIRE (own != nullptr);
  CHECK_FALSE (memctx_free_checked (&tl_state, own));
  CHECK_FALSE (memctx_free_checked (&tl_state, own + 50 * KIB));
  CHECK (memctx_foreign_free_count () == refused + 5);
  CHECK (memctx_ptr_context (&tl_state, own) == arena);	/* still the arena's: the block did not go back */

  memctx_arena_delete (arena);
  clean_thread ();
}

TEST_CASE ("AR3 a row window's late free does nothing, counts nothing, fails no check", "[contract]")
{
  backend ();
  MEMCTX *root = memctx_create (nullptr, "exec", MEMCTX_GENERAL, nullptr);
  REQUIRE (root != nullptr);
  MEMCTX *window = memctx_create (root, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (window != nullptr);
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();

  /* row 1: a node's result */
  char *v1 = (char *) memctx_alloc (window, 48);
  REQUIRE (v1 != nullptr);
  memset (v1, 0x11, 48);
  CHECK_FALSE (memctx_free_checked (&tl_state, v1));	/* live: still nothing to do, the rewind takes it */

  /* row 2: the rewind, the operand's value takes the rewound memory, then the node clears its previous result */
  memctx_reset (window);
  char *v2 = (char *) memctx_alloc (window, 48);
  REQUIRE (v2 == v1);		/* the same address, carved again */
  memset (v2, 0x22, 48);
  char *bump = window->bump_ptr;
  CHECK_FALSE (memctx_free_checked (&tl_state, v1));	/* the late free */
  CHECK (window->bump_ptr == bump);
  CHECK ((unsigned char) v2[0] == 0x22);
  CHECK ((unsigned char) v2[47] == 0x22);
  char *v3 = (char *) memctx_alloc (window, 48);
  CHECK (v3 == v2 + 48);	/* the live value was not given out again */

  /* the scan closes; the execution's end clears the attribute values and the nodes' last results */
  memctx_delete (window);
  CHECK_FALSE (memctx_free_checked (&tl_state, v2));
  CHECK_FALSE (memctx_free_checked (&tl_state, v3));
  memctx_free (v2);

  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed.load () == checks);
  memctx_delete (root);
  clean_thread ();
}

TEST_CASE ("AR4 in a GENERAL context the late free of a rewound address frees the value carved there now", "[contract]")
{
  backend ();
  MEMCTX *general = memctx_create (nullptr, "not_a_window", MEMCTX_GENERAL, nullptr);
  REQUIRE (general != nullptr);
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();

  /* row 1 */
  char *v1 = (char *) memctx_alloc (general, 48);
  REQUIRE (v1 != nullptr);
  /* row 2: the reset, the operand's value at the same address in the new epoch */
  memctx_reset (general);
  char *v2 = (char *) memctx_alloc (general, 48);
  REQUIRE (v2 == v1);
  memset (v2, 0x22, 48);
  /* the node clears its previous result: v1's address, v2's chunk */
  const bool freed = memctx_free_checked (&tl_state, v1);
  CHECK (freed);		/* taken for a free of the live chunk: an epoch cannot tell them apart */
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed.load () == checks);
  /* the node's new result lands on the operand's value */
  char *v3 = (char *) memctx_alloc (general, 48);
  CHECK (v3 == v2);

  /* and the late free the epoch does tell (the address not carved again yet) is a refusal: a debug build stops */
  char *v4 = (char *) memctx_alloc (general, 200);
  REQUIRE (v4 != nullptr);
  memctx_reset (general);
  CHECK_FALSE (memctx_free_checked (&tl_state, v4));
  CHECK (memctx_foreign_free_count () == refused + 1);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks + 1);
#endif
  memctx_delete (general);
  clean_thread ();
}

TEST_CASE ("AR5 a realloc of a closed arena's pointer stops a debug build", "[contract]")
{
  backend ();
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  char *p = (char *) memctx_arena_alloc (arena, 64);
  REQUIRE (p != nullptr);
  memset (p, 0x33, 64);
  char *bump = arena->bump_ptr;
  const int checks = g_check_failed.load ();

  char *q = (char *) memctx_realloc_ptr (p, 128);
#if !defined (NDEBUG)
  CHECK (q == nullptr);
  CHECK (g_check_failed.load () == checks + 1);
  CHECK (g_last_check == REALLOC_REASON);
  CHECK (arena->bump_ptr == bump);
#else
  /* as a ROW value: the latest allocation grows in place */
  CHECK (q == p);
  CHECK (arena->bump_ptr == p + 128);
  CHECK (g_check_failed.load () == checks);
#endif
  CHECK ((unsigned char) p[63] == 0x33);

  /* a value moved out of its context by a realloc past memctx_bypass_size lets its old copy go through
   * memctx_free_moved (): the same check */
  char *own = (char *) memctx_arena_alloc (arena, 100 * KIB);
  REQUIRE (own != nullptr);
  const int checks2 = g_check_failed.load ();
  memctx_free_moved (own);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks2 + 1);
  CHECK (g_last_check == REALLOC_REASON);
#else
  CHECK (g_check_failed.load () == checks2);
#endif
  memctx_arena_delete (arena);
  clean_thread ();
}

TEST_CASE ("AR6 a pointer of a deleted arena, or one freed on another thread, is not judged", "[contract]")
{
  backend ();
  MEMCTX *arena = memctx_arena_create (nullptr, "arena", nullptr);
  REQUIRE (arena != nullptr);
  char *p = (char *) memctx_arena_alloc (arena, 64);
  REQUIRE (p != nullptr);
  memset (p, 0x44, 64);
  char *blk = block_start (p);
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();

  /* another thread: the head names this thread, not it -- nothing of the block or the context is read */
  REQUIRE (mprotect (blk, 8 * KIB, PROT_NONE) == 0);
  bool freed = true;
  std::thread other ([&] ()
  {
    freed = memctx_free_checked (&tl_state, p);
  });
  other.join ();
  REQUIRE (mprotect (blk, 8 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK_FALSE (freed);
  CHECK ((unsigned char) p[0] == 0x44);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed.load () == checks);

  /* the arena is gone: its block waits in the thread's cache, nobody's */
  memctx_arena_delete (arena);
  CHECK (memctx_is_row_ptr (p));
  CHECK (memctx_ptr_context (&tl_state, p) == nullptr);
  tl_state.row_base = 0;
  REQUIRE (mprotect (blk, 8 * KIB, PROT_NONE) == 0);
  freed = memctx_free_checked (&tl_state, p);
  REQUIRE (mprotect (blk, 8 * KIB, PROT_READ | PROT_WRITE) == 0);
  CHECK_FALSE (freed);
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed.load () == checks);

  /* a row window takes the block next: the head says a window's now */
  MEMCTX *window = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (window != nullptr);
  if (block_start (window) == blk)
    {
      CHECK (head_word (window) == (uintptr_t) window);
    }
  CHECK_FALSE (memctx_free_checked (&tl_state, p));
  CHECK (memctx_foreign_free_count () == refused);
  CHECK (g_check_failed.load () == checks);
  memctx_delete (window);
  clean_thread ();
}

TEST_CASE ("AR7 a closed arena's large chunk is the arena's, though it lies in a GENERAL segment", "[contract]")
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
  CHECK_FALSE (memctx_is_row_ptr (big));
  CHECK_FALSE (memctx_is_row_ptr (huge));
  CHECK (big == block_start (big));
  CHECK ((head_word (big) & MEMCTX_HEAD_BITS) == (MEMCTX_HEAD_LARGE | MEMCTX_HEAD_CLOSED));
  CHECK ((head_word (huge) & MEMCTX_HEAD_BITS) == (MEMCTX_HEAD_LARGE | MEMCTX_HEAD_CLOSED));
  CHECK ((MEMCTX *) (head_word (big) & ~MEMCTX_HEAD_BITS) == arena);
  CHECK (memctx_mem_allocated (arena, false) == held0 + 256 * KIB + 3 * MIB);
  CHECK (memctx_ptr_context (&tl_state, big) == arena);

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
  CHECK (memctx_foreign_free_count () == refused + 4);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks + 4);
  CHECK (g_last_check == FREE_REASON);
#else
  CHECK (g_check_failed.load () == checks);
#endif
  CHECK (memctx_ptr_context (&tl_state, big) == arena);
  CHECK (memctx_ptr_context (&tl_state, huge) == arena);
  CHECK ((unsigned char) big[0] == 0x6b);
  CHECK ((unsigned char) big[200 * KIB - 1] == 0x6b);
  CHECK (memctx_mem_allocated (arena, false) == held0 + 256 * KIB + 3 * MIB);

  /* a realloc: a debug build stops there; a release build resizes the value as any other, and the arena's block is
   * not let go */
  const int checks2 = g_check_failed.load ();
  char *same = (char *) memctx_realloc_ptr (big, 250 * KIB);
  char *moved = (char *) memctx_realloc_ptr (big, 300 * KIB);
#if !defined (NDEBUG)
  CHECK (same == nullptr);
  CHECK (moved == nullptr);
  CHECK (g_check_failed.load () == checks2 + 2);
  CHECK (g_last_check == REALLOC_REASON);
#else
  CHECK (same == big);		/* fits its block */
  REQUIRE (moved != nullptr);
  CHECK (moved != big);
  CHECK ((unsigned char) moved[200 * KIB - 1] == 0x6b);
  CHECK (g_check_failed.load () == checks2);
#endif
  CHECK (memctx_ptr_context (&tl_state, big) == arena);
  /* ... nor when its value was moved out of the contexts (memctx_free_moved ()) */
  const int checks3 = g_check_failed.load ();
  memctx_free_moved (big);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks3 + 1);
  CHECK (g_last_check == REALLOC_REASON);
#else
  CHECK (g_check_failed.load () == checks3);
#endif
  CHECK (memctx_ptr_context (&tl_state, big) == arena);
  CHECK ((unsigned char) big[0] == 0x6b);

  /* its operator's own release (the GROUP BY merge table's slots): no check fails, nothing is counted */
  const uint64_t refused2 = memctx_foreign_free_count ();
  const int checks4 = g_check_failed.load ();
  const size_t held1 = memctx_mem_allocated (arena, false);
  memctx_free_large (big);
  CHECK (memctx_ptr_context (&tl_state, big) == nullptr);
  CHECK (memctx_mem_allocated (arena, false) == held1 - 256 * KIB);
  CHECK (memctx_foreign_free_count () == refused2);
  CHECK (g_check_failed.load () == checks4);

  /* what is left goes with the arena */
  memctx_arena_delete (arena);
  CHECK (memctx_ptr_context (&tl_state, huge) == nullptr);
  clean_thread ();
}
