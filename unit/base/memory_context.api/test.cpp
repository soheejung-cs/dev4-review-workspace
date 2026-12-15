/*
 * CBRD-28848 phase 1 -- memory contexts (src/base/memory_context.c, server).
 *
 * The API the executor relies on: a context tree whose reset deletes the children and calls the callbacks (latest
 * first) before releasing memory, two kinds (GENERAL size classes with an 8 byte header and a free list; ROW pointer
 * bump with no header), blocks aligned to a 64 KiB slot inside one reserved range so that the header of the block
 * holding a pointer names its context, a per-thread cache of released runs capped by memctx_thread_cache_size (the
 * rest goes back with MADV_DONTNEED and reads zero after), and block granular accounting.
 *
 *   T1  [contract] tree: reset deletes the children (each child's subtree first), then calls the callbacks latest
 *       first; delete does the same and leaves no live context
 *   T2  [contract] GENERAL: every pointer 16 byte aligned; a freed chunk is the next allocation of its class
 *   T3  [contract] size classes: chunk totals 16 B .. 8 KiB (header included), boundaries exact
 *   T4  [contract] a large chunk takes a block of its own and gives it back at its free (accounting drops at once)
 *   T5  [contract] owner lookup: the block header of any pointer names its context and kind
 *   T6  [contract] block cache: a thread keeps released runs up to the cap, the rest goes back to the system (its
 *       header reads zero); the next context takes the cached runs first
 *   T7  [contract] address range test: context pointers in, malloc/stack/NULL out
 *   T8  [contract] accounting: context (recursive), thread and server totals follow every block
 *   T9  [contract] ROW late free: a free after the reset, after the delete (block cached) and after the run went back
 *       to the system does nothing; a run never changes kind (a released ROW block never serves a GENERAL context)
 *   T10 [contract] realloc: GENERAL in place within the class, copy beyond; ROW in place for the latest allocation,
 *       copy (bytes up to the bump pointer) otherwise
 *   T11 [contract] ROW reset rewinds the first block: the next row gets the same address
 *   T12 [contract] embedded (memctx_init) root and a child whose MEMCTX is a chunk of its parent
 *   T13 [contract] the range's free runs: split, coalesce of GENERAL neighbours only (ROW runs never merge)
 *   T14 [contract] memctx_thread_final () gives every cached run back
 *   T15 [contract] two threads with their own contexts and caches, the range shared: no interference, totals back
 *   T16 [contract] runs up to memctx_bypass_size (1 MiB) take their exact length -- a 1 MiB request 17 slots -- and
 *       the accounting counts exactly those bytes; a released run that does not fit the kept cap waits on the pending
 *       list and the next request of its length takes it back
 *   T17 [contract] a request above memctx_bypass_size is refused (NULL: the caller takes the existing heap), counted
 *       in a debug build; with the threshold raised, a run longer than any cache holds goes back to the system at
 *       its release
 *   T18 [contract] pending runs past 64 MiB go back down to 32 MiB, the oldest first; the trim returns the rest
 *   T19 [contract] the threshold itself still fits a context; usable size of small, large and row values
 *   T20 [contract] (PR#9229 review, r4924474597) a ROW request within 16 bytes of SIZE_MAX, whose rounding wraps to
 *       0, is refused (NULL, the bump pointer and the latest allocation unchanged) -- on the release build's inline
 *       path as on the checked one
 *   T21 [contract] (PR#9229 review, r4924474585) the slot states tell what an address is without reading it: the
 *       start of a GENERAL or ROW run a thread holds, the inside of a run, a slot whose run went back to the system
 *       (its kind stays), a slot never handed out, an address outside the range; a late free of a row value does
 *       nothing, a late free of a GENERAL address -- or of an address in a slot never handed out, whose memory is
 *       not even readable -- is refused and counted
 *   D1  [contract] (debug build) double free, a free of a pointer that is no chunk, a context used by another thread,
 *       deleting the current context: each detected; freed GENERAL bytes and rewound ROW bytes are poisoned (0x7f)
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (a thread_local state instead of
 * the thread entry's), memctx_check_failed () (counts instead of asserting), memctx_debug_log_bypass () (no log).
 * The range is reserved once for the process: 256 MiB, thread cache 256 KiB (4 slots), bypass 1 MiB (the default).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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

/* the debug build's error log line (er_log_debug reads the parameters, which a unit binary does not load) */
void
memctx_debug_log_bypass (INT64, size_t)
{
}

/* ---- hooks (hooks.cpp, appended to the TU) ---- */
MEMCTX_BLOCK *memctx_hook_global_get (int kind, uint32_t nslots);
void memctx_hook_global_put (MEMCTX_BLOCK *blk, int kind, uint32_t nslots);
bool memctx_hook_coalesce (int kind);
int memctx_hook_free_runs (int kind, uint32_t nslots);
size_t memctx_hook_cache_cap (void);
int memctx_hook_state (void);

static const size_t RESERVE = (size_t) 256 * 1024 * 1024;
static const size_t CACHE_CAP = (size_t) 256 * 1024;
static const size_t BYPASS = (size_t) 1024 * 1024;

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, RESERVE, CACHE_CAP, BYPASS };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  REQUIRE (memctx_is_enabled ());
}

/* every context of the case deleted, nothing held */
static void
clean_thread ()
{
  REQUIRE (tl_state.live_contexts == 0);
  REQUIRE (tl_state.mem_allocated == 0);
  REQUIRE (tl_state.current == nullptr);
}

static std::string g_order;

static void
record (void *arg)
{
  g_order += (const char *) arg;
}

TEST_CASE ("T1 tree reset and delete, callback order", "[contract]")
{
  backend ();
  MEMCTX *root = memctx_create (nullptr, "root", MEMCTX_GENERAL, nullptr);
  REQUIRE (root != nullptr);
  MEMCTX *a = memctx_create (root, "a", MEMCTX_GENERAL, nullptr);
  MEMCTX *b = memctx_create (root, "b", MEMCTX_ROW, nullptr);
  MEMCTX *c = memctx_create (a, "c", MEMCTX_ROW, nullptr);
  REQUIRE ((a && b && c));
  REQUIRE (tl_state.live_contexts == 4);

  MEMCTX_CALLBACK cb1, cb2, cba, cbc, cbb;
  memctx_register_reset_callback (root, &cb1, record, (void *) "1");
  memctx_register_reset_callback (root, &cb2, record, (void *) "2");
  memctx_register_reset_callback (a, &cba, record, (void *) "A");
  memctx_register_reset_callback (c, &cbc, record, (void *) "C");
  memctx_register_reset_callback (b, &cbb, record, (void *) "B");
  (void) memctx_alloc (c, 100);
  (void) memctx_alloc (b, 100);

  g_order.clear ();
  memctx_reset (root);
  /* the newest child first (b), then a's subtree (c before a), then root's callbacks latest first */
  CHECK (g_order == "BCA21");
  CHECK (root->first_child == nullptr);
  CHECK (tl_state.live_contexts == 1);
  /* a reset forgets the callbacks */
  g_order.clear ();
  memctx_reset (root);
  CHECK (g_order.empty ());

  MEMCTX *d = memctx_create (root, "d", MEMCTX_ROW, nullptr);
  MEMCTX_CALLBACK cbd;
  memctx_register_reset_callback (d, &cbd, record, (void *) "D");
  g_order.clear ();
  memctx_delete (root);
  CHECK (g_order == "D");
  clean_thread ();
}

TEST_CASE ("T2 GENERAL alignment and free list reuse", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  const size_t sizes[] = { 1, 8, 9, 24, 25, 100, 1000, 4088, 4089, 8184 };
  std::vector<void *> ptrs;
  for (size_t sz : sizes)
    {
      void *p = memctx_alloc (g, sz);
      REQUIRE (p != nullptr);
      CHECK (((uintptr_t) p % MEMCTX_ALIGN) == 0);
      memset (p, 0xab, sz);
      ptrs.push_back (p);
    }
  /* LIFO free list per class */
  for (size_t i = 0; i < ptrs.size (); i++)
    {
      memctx_free (ptrs[i]);
      void *again = memctx_alloc (g, sizes[i]);
      CHECK (again == ptrs[i]);
    }
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T3 size class boundaries", "[contract]")
{
  for (int cls = 0; cls < MEMCTX_NUM_CLASSES; cls++)
    {
      const size_t total = (size_t) 1 << (cls + MEMCTX_MIN_CLASS_SHIFT);
      const size_t cap = total - MEMCTX_CHUNK_HEADER_SIZE;
      CHECK (memctx_size_class (cap) == cls);
      if (cls > 0)
	{
	  CHECK (memctx_size_class (cap - ((total / 2) - 1)) == cls);	/* the smallest request of the class */
	  CHECK (memctx_size_class ((total / 2) - MEMCTX_CHUNK_HEADER_SIZE) == cls - 1);
	}
    }
  CHECK (memctx_size_class (0) == 0);
  CHECK (MEMCTX_MAX_SMALL == 8184);
}

TEST_CASE ("T4 large chunk returns its block at once", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  const size_t before = memctx_mem_allocated (g, false);
  const size_t server_before = memctx_server_mem_allocated ();
  void *big = memctx_alloc (g, 100 * 1024);
  REQUIRE (big != nullptr);
  CHECK (((uintptr_t) big % MEMCTX_ALIGN) == 0);
  memset (big, 1, 100 * 1024);
  MEMCTX_BLOCK *blk = memctx_block_of (big);
  CHECK (blk->large == 1);
  CHECK (blk->nslots == 2);	/* 80 + 100 KiB in 64 KiB slots */
  CHECK (memctx_mem_allocated (g, false) == before + 2 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_server_mem_allocated () == server_before + 2 * MEMCTX_SLOT_SIZE);
  memctx_free (big);
  CHECK (memctx_mem_allocated (g, false) == before);
  CHECK (memctx_server_mem_allocated () == server_before);
  CHECK (blk->owner == nullptr);
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T5 owner and kind from the block header", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  for (int i = 0; i < 200; i++)
    {
      void *pg = memctx_alloc (g, 1 + (i * 37) % 3000);
      void *pr = memctx_alloc (r, 1 + (i * 53) % 9000);
      REQUIRE ((pg && pr));
      CHECK (memctx_block_of (pg)->owner == g);
      CHECK (memctx_block_of (pg)->kind == MEMCTX_GENERAL);
      CHECK (memctx_block_of (pr)->owner == r);
      CHECK (memctx_block_of (pr)->kind == MEMCTX_ROW);
      CHECK (memctx_is_row_ptr (pr));
      CHECK_FALSE (memctx_is_row_ptr (pg));
    }
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T6 block cache cap and return", "[contract]")
{
  backend ();
  REQUIRE (memctx_hook_cache_cap () == CACHE_CAP);
  /* start from an empty cache */
  memctx_thread_final (&tl_state);
  REQUIRE (tl_state.cached_bytes == 0);

  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE (r != nullptr);
  std::vector<MEMCTX_BLOCK *> blocks;
  for (int i = 0; i < 24; i++)
    {
      /* four 16000 byte rows fill a 64 KiB block: six blocks */
      void *p = memctx_alloc (r, 16000);
      REQUIRE (p != nullptr);
      memset (p, 2, 16000);
      if (blocks.empty () || blocks.back () != memctx_block_of (p))
	{
	  blocks.push_back (memctx_block_of (p));
	}
    }
  REQUIRE (blocks.size () == 6);
  const size_t cached_server_before = memctx_server_mem_cached ();
  memctx_delete (r);
  /* the self-hosted first block and three others fit the 4 slot cap; two wait on the pending list -- no system call
   * on the free path */
  CHECK (tl_state.cached_bytes == CACHE_CAP);
  CHECK (tl_state.pending_bytes == 2 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_server_mem_cached () == cached_server_before + 6 * MEMCTX_SLOT_SIZE);
  auto count = [&blocks] (int &zeroed, int &kept)
  {
    zeroed = kept = 0;
    for (MEMCTX_BLOCK *b : blocks)
      {
	if (b->kind == MEMCTX_KIND_NONE && b->magic == 0)
	  {
	    zeroed++;		/* MADV_DONTNEED: its pages went back, the header with them */
	  }
	else if (b->kind == MEMCTX_ROW && b->owner == nullptr)
	  {
	    kept++;
	  }
      }
  };
  int zeroed, kept;
  count (zeroed, kept);
  CHECK (zeroed == 0);
  CHECK (kept == 6);
  /* the end of the query returns the pending ones together */
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.pending_bytes == 0);
  CHECK (memctx_server_mem_cached () == cached_server_before + CACHE_CAP);
  count (zeroed, kept);
  CHECK (zeroed == 2);
  CHECK (kept == 4);

  /* the next ROW context takes cached runs first */
  MEMCTX *r2 = memctx_create (nullptr, "r2", MEMCTX_ROW, nullptr);
  REQUIRE (r2 != nullptr);
  CHECK (tl_state.cached_bytes == CACHE_CAP - MEMCTX_SLOT_SIZE);
  bool reused = false;
  for (MEMCTX_BLOCK *b : blocks)
    {
      reused = reused || (b == memctx_block_of (r2));
    }
  CHECK (reused);
  memctx_delete (r2);
  clean_thread ();
}

TEST_CASE ("T7 address range test", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  void *p = memctx_alloc (g, 64);
  int on_stack = 0;
  void *m = malloc (64);
  CHECK (memctx_owns_ptr (p));
  CHECK (memctx_owns_ptr (g));	/* a self-hosted root lives in its own block */
  CHECK_FALSE (memctx_owns_ptr (m));
  CHECK_FALSE (memctx_owns_ptr (&on_stack));
  CHECK_FALSE (memctx_owns_ptr (nullptr));
  CHECK (memctx_owns_ptr (memctx_Range_start));
  CHECK_FALSE (memctx_owns_ptr (memctx_Range_end));
  CHECK (memctx_owns_ptr (memctx_Range_end - 1));
  CHECK ((size_t) (memctx_Range_end - memctx_Range_start) == RESERVE);
  CHECK (((uintptr_t) memctx_Range_start % MEMCTX_SLOT_SIZE) == 0);
  free (m);
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T8 accounting", "[contract]")
{
  backend ();
  const size_t server0 = memctx_server_mem_allocated ();
  MEMCTX root;
  REQUIRE (memctx_init (&root, nullptr, "root", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  CHECK (memctx_mem_allocated (&root, true) == 0);	/* no block until the first allocation */
  MEMCTX *g = memctx_create (&root, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  /* root holds g's MEMCTX, g holds r's */
  CHECK (memctx_mem_allocated (&root, false) == MEMCTX_SLOT_SIZE);
  CHECK (memctx_mem_allocated (g, false) == MEMCTX_SLOT_SIZE);
  (void) memctx_alloc (r, 30000);	/* the first allocation: a normal block, kept by the resets */
  CHECK (r->keeper != nullptr);
  CHECK (memctx_mem_allocated (r, false) == MEMCTX_SLOT_SIZE);
  for (int i = 0; i < 4; i++)
    {
      (void) memctx_alloc (r, 10000);	/* three fit the rest of the block, the fourth takes a second */
    }
  (void) memctx_alloc (r, 60000);	/* above MEMCTX_ROW_MAX_BUMP, more than the 55472 bytes left: a block of its own */
  (void) memctx_alloc (g, 20 * 1024);	/* a large chunk: a block of its own */
  CHECK (memctx_mem_allocated (r, false) == 3 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_mem_allocated (g, false) == 2 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_mem_allocated (&root, true) == 6 * MEMCTX_SLOT_SIZE);
  CHECK (tl_state.mem_allocated == 6 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_server_mem_allocated () == server0 + 6 * MEMCTX_SLOT_SIZE);
  memctx_reset (r);
  CHECK (memctx_mem_allocated (r, false) == MEMCTX_SLOT_SIZE);	/* the first block stays */
  CHECK (memctx_mem_allocated (&root, true) == 4 * MEMCTX_SLOT_SIZE);
  memctx_delete (&root);
  CHECK (memctx_server_mem_allocated () == server0);
  clean_thread ();
}

TEST_CASE ("T9 ROW late free does nothing, kinds stay apart", "[contract]")
{
  backend ();
  memctx_thread_final (&tl_state);
  MEMCTX root;
  REQUIRE (memctx_init (&root, nullptr, "root", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  MEMCTX *r = memctx_create (&root, "r", MEMCTX_ROW, nullptr);
  REQUIRE (r != nullptr);
  char *p = (char *) memctx_alloc (r, 40);
  REQUIRE (p != nullptr);
  MEMCTX_BLOCK *rblk = memctx_block_of (p);
  memctx_reset (r);
  char *bump = r->bump_ptr;
  memctx_free (p);		/* after the reset */
  CHECK (r->bump_ptr == bump);
  memctx_delete (&root);	/* the ROW block goes to the cache */
  CHECK (rblk->kind == MEMCTX_ROW);
  CHECK (rblk->owner == nullptr);
  memctx_free (p);		/* after the delete */

  /* a GENERAL context never takes the cached ROW block */
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  void *q = memctx_alloc (g, 10);
  CHECK (memctx_block_of (q) != rblk);
  CHECK (memctx_block_of (g) != rblk);
  MEMCTX_BLOCK *gblk = memctx_block_of (g);
  memctx_delete (g);		/* its GENERAL block goes to the cache */
  CHECK (gblk->kind == MEMCTX_GENERAL);

  /* nor does a ROW context take a cached GENERAL block (a late free of its old chunks would then be a no-op where a
   * free list was meant, and a row value's late free a free list push) */
  MEMCTX *r2 = memctx_create (nullptr, "r2", MEMCTX_ROW, nullptr);
  REQUIRE (r2 != nullptr);
  CHECK (memctx_block_of (r2) != gblk);
  CHECK (memctx_block_of (r2)->kind == MEMCTX_ROW);
  CHECK (gblk->kind == MEMCTX_GENERAL);
  memctx_delete (r2);

  /* after the run went back to the system: its header reads zero, the free still does nothing */
  memctx_thread_final (&tl_state);
  CHECK (rblk->kind == MEMCTX_KIND_NONE);
  memctx_free (p);
  void *reused = memctx_realloc_ptr (p, 10);
  CHECK (reused == nullptr);
  clean_thread ();
}

TEST_CASE ("T10 realloc", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  char *a = (char *) memctx_alloc (g, 20);	/* class of 32: 24 bytes */
  memcpy (a, "0123456789abcdefghi", 20);
  CHECK (memctx_realloc (g, a, 24) == a);
  char *b = (char *) memctx_realloc (g, a, 100);
  REQUIRE (b != nullptr);
  CHECK (b != a);
  CHECK (memcmp (b, "0123456789abcdefghi", 20) == 0);
  CHECK (memctx_alloc (g, 20) == a);	/* the old chunk was freed */
  char *big = (char *) memctx_realloc (g, b, 50000);	/* into a large chunk */
  REQUIRE (big != nullptr);
  CHECK (memcmp (big, "0123456789abcdefghi", 20) == 0);
  CHECK (memctx_block_of (big)->large == 1);

  char *x = (char *) memctx_alloc (r, 16);
  memcpy (x, "row-value-0123", 15);
  char *x2 = (char *) memctx_realloc (r, x, 200);	/* the latest: grows in place */
  CHECK (x2 == x);
  char *y = (char *) memctx_alloc (r, 16);
  memcpy (y, "second", 7);
  char *x3 = (char *) memctx_realloc (r, x, 400);	/* not the latest: copied */
  REQUIRE (x3 != nullptr);
  CHECK (x3 != x);
  CHECK (memcmp (x3, "row-value-0123", 15) == 0);
  CHECK (memcmp (y, "second", 7) == 0);
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T11 ROW reset rewinds the first block", "[contract]")
{
  backend ();
  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE (r != nullptr);
  void *first = memctx_alloc (r, 33);
  for (int row = 0; row < 1000; row++)
    {
      memctx_reset (r);
      void *p = memctx_alloc (r, 33);
      CHECK (p == first);
      (void) memctx_alloc (r, 100);
    }
  CHECK_FALSE (r->reset_slow);
  memctx_delete (r);
  clean_thread ();
}

TEST_CASE ("T12 embedded root, child header from its parent", "[contract]")
{
  backend ();
  MEMCTX root;
  REQUIRE (memctx_init (&root, nullptr, "root", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  MEMCTX *child = memctx_create (&root, "child", MEMCTX_ROW, nullptr);
  REQUIRE (child != nullptr);
  CHECK (memctx_owns_ptr (child));
  CHECK (memctx_block_of (child)->owner == &root);
  memctx_delete (child);
  /* the MEMCTX chunk went back to the parent's free list */
  CHECK (memctx_alloc (&root, sizeof (MEMCTX)) == (void *) child);
  memctx_delete (&root);
  CHECK_FALSE (memctx_init (&root, nullptr, "bad", (MEMCTX_KIND) 7, nullptr) == NO_ERROR);
  clean_thread ();
}

TEST_CASE ("T13 free runs split and coalesce: GENERAL runs only", "[contract]")
{
  backend ();
  /* three neighbours fresh from the range (one thread here: nobody else takes slots in between) */
  MEMCTX_BLOCK *a = memctx_hook_global_get (MEMCTX_GENERAL, 1);
  MEMCTX_BLOCK *b = memctx_hook_global_get (MEMCTX_GENERAL, 1);
  MEMCTX_BLOCK *c = memctx_hook_global_get (MEMCTX_ROW, 1);
  MEMCTX_BLOCK *d = memctx_hook_global_get (MEMCTX_ROW, 1);
  REQUIRE ((a && b && c && d));
  if ((char *) b != (char *) a + MEMCTX_SLOT_SIZE || (char *) c != (char *) b + MEMCTX_SLOT_SIZE
      || (char *) d != (char *) c + MEMCTX_SLOT_SIZE)
    {
      WARN ("the range gave no fresh neighbours (free runs of earlier cases): split/coalesce checks skipped");
      memctx_hook_global_put (a, MEMCTX_GENERAL, 1);
      memctx_hook_global_put (b, MEMCTX_GENERAL, 1);
      memctx_hook_global_put (c, MEMCTX_ROW, 1);
      memctx_hook_global_put (d, MEMCTX_ROW, 1);
      return;
    }
  const int gen2_before = memctx_hook_free_runs (MEMCTX_GENERAL, 2);
  const int row2_before = memctx_hook_free_runs (MEMCTX_ROW, 2);
  memctx_hook_global_put (a, MEMCTX_GENERAL, 1);
  memctx_hook_global_put (b, MEMCTX_GENERAL, 1);
  memctx_hook_global_put (c, MEMCTX_ROW, 1);
  memctx_hook_global_put (d, MEMCTX_ROW, 1);
  /* GENERAL neighbours merge; the ROW neighbour stays apart */
  CHECK (memctx_hook_coalesce (MEMCTX_GENERAL));
  CHECK (memctx_hook_free_runs (MEMCTX_GENERAL, 2) == gen2_before + 1);
  CHECK (memctx_hook_free_runs (MEMCTX_GENERAL, 3) == 0);
  /* ROW runs never merge: a slot that started a ROW run must stay a first slot (a late free reads its header) */
  CHECK_FALSE (memctx_hook_coalesce (MEMCTX_ROW));
  CHECK (memctx_hook_free_runs (MEMCTX_ROW, 2) == row2_before);
  MEMCTX_BLOCK *ab = memctx_hook_global_get (MEMCTX_GENERAL, 2);
  CHECK (ab == a);
  /* split: one slot of the two-slot run, the rest back as a one-slot run */
  memctx_hook_global_put (ab, MEMCTX_GENERAL, 2);
  (void) memctx_hook_coalesce (MEMCTX_GENERAL);
  MEMCTX_BLOCK *one = memctx_hook_global_get (MEMCTX_GENERAL, 1);
  MEMCTX_BLOCK *two = memctx_hook_global_get (MEMCTX_GENERAL, 1);
  CHECK ((one == a || one == b));
  CHECK ((two == a || two == b));
  CHECK (one != two);
  memctx_hook_global_put (one, MEMCTX_GENERAL, 1);
  memctx_hook_global_put (two, MEMCTX_GENERAL, 1);
}

TEST_CASE ("T14 thread final gives the cache back", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  (void) memctx_alloc (g, 8000);
  (void) memctx_alloc (g, 8000);
  memctx_delete (g);
  CHECK (tl_state.cached_bytes > 0);
  const size_t server_cached = memctx_server_mem_cached ();
  const size_t mine = tl_state.cached_bytes + tl_state.pending_bytes;
  memctx_thread_final (&tl_state);
  CHECK (tl_state.cached_bytes == 0);
  CHECK (tl_state.pending_bytes == 0);
  CHECK (memctx_server_mem_cached () == server_cached - mine);
  for (int k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      for (int n = 0; n < MEMCTX_CACHE_MAX_RUN; n++)
	{
	  CHECK (tl_state.cache[k][n] == nullptr);
	  CHECK (tl_state.pending[k][n] == nullptr);
	}
    }
}

TEST_CASE ("T15 two threads, own contexts, shared range", "[contract]")
{
  backend ();
  const size_t server0 = memctx_server_mem_allocated ();
  std::atomic<int> bad {0};
  auto work = [&bad] (int seed)
  {
    MEMCTX root;
    if (memctx_init (&root, nullptr, "root", MEMCTX_GENERAL, nullptr) != NO_ERROR)
      {
	bad++;
	return;
      }
    MEMCTX *r = memctx_create (&root, "r", MEMCTX_ROW, nullptr);
    std::vector<void *> live;
    for (int i = 0; i < 20000 && r != nullptr; i++)
      {
	if (i % 100 == 0)
	  {
	    memctx_reset (r);
	  }
	char *v = (char *) memctx_alloc (r, 1 + (i * seed) % 20000);
	void *c = memctx_alloc (&root, 1 + (i * 7 + seed) % 12000);
	if (v == nullptr || c == nullptr || memctx_block_of (v)->owner != r || memctx_block_of (c)->owner != &root)
	  {
	    bad++;
	    break;
	  }
	v[0] = (char) i;
	live.push_back (c);
	if (live.size () > 50)
	  {
	    memctx_free (live.front ());
	    live.erase (live.begin ());
	  }
      }
    memctx_delete (&root);
    if (tl_state.live_contexts != 0 || tl_state.mem_allocated != 0)
      {
	bad++;
      }
    memctx_thread_final (&tl_state);
  };
  std::thread t1 (work, 13);
  std::thread t2 (work, 31);
  t1.join ();
  t2.join ();
  CHECK (bad == 0);
  CHECK (memctx_server_mem_allocated () == server0);
}

TEST_CASE ("T16 runs up to the threshold: exact length, exact accounting, pending reuse", "[contract]")
{
  backend ();
  memctx_thread_final (&tl_state);
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  (void) memctx_alloc (r, 100);	/* r's first block: the keeper, so the large ROW request below takes its own */
  const size_t g0 = memctx_mem_allocated (g, false), r0 = memctx_mem_allocated (r, false);
  const size_t thread0 = tl_state.mem_allocated, server0 = memctx_server_mem_allocated ();

  /* 72 + 8 + 200 KiB: 4 slots, not rounded up */
  void *m = memctx_alloc (g, (size_t) 200 << 10);
  REQUIRE (m != nullptr);
  CHECK (memctx_block_of (m)->nslots == 4);
  CHECK (memctx_mem_allocated (g, false) == g0 + 4 * MEMCTX_SLOT_SIZE);
  /* 1 MiB, the threshold: header and chunk header make 17 slots */
  void *a = memctx_alloc (g, BYPASS);
  REQUIRE (a != nullptr);
  memset (a, 3, BYPASS);
  CHECK (memctx_block_of (a)->nslots == 17);
  CHECK (memctx_mem_allocated (g, false) == g0 + 21 * MEMCTX_SLOT_SIZE);
  /* a ROW request of 1 MiB: 64 + 1 MiB, 17 slots of the ROW kind */
  void *ra = memctx_alloc (r, BYPASS);
  REQUIRE (ra != nullptr);
  CHECK (memctx_block_of (ra)->nslots == 17);
  CHECK (memctx_block_of (ra)->kind == MEMCTX_ROW);
  CHECK (memctx_block_of (ra) != memctx_block_of (a));
  CHECK (memctx_mem_allocated (r, false) == r0 + 17 * MEMCTX_SLOT_SIZE);
  /* the thread and the server count the run bytes, nothing more */
  CHECK (tl_state.mem_allocated == thread0 + 38 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_server_mem_allocated () == server0 + 38 * MEMCTX_SLOT_SIZE);

  /* released: 17 slots do not fit the 4 slot kept cap, so the run waits on the pending list, still writable */
  const size_t pending0 = tl_state.pending_bytes;
  memctx_free (a);
  CHECK (tl_state.pending_bytes == pending0 + 17 * MEMCTX_SLOT_SIZE);
  CHECK (memctx_block_of (a)->kind == MEMCTX_GENERAL);
  CHECK (memctx_mem_allocated (g, false) == g0 + 4 * MEMCTX_SLOT_SIZE);
  /* a request of the same run length takes it back without the range */
  void *b = memctx_alloc (g, BYPASS - 16);	/* still 17 slots */
  CHECK (b == a);
  CHECK (tl_state.pending_bytes == pending0);
  memctx_free (b);
  memctx_free (m);
  memctx_delete (g);
  /* the end of the query: the pending runs go back, their headers with their pages */
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.pending_bytes == 0);
  CHECK (memctx_block_of (a)->kind == MEMCTX_KIND_NONE);
  CHECK (memctx_server_mem_allocated () == server0 - thread0);	/* g and r held every block of the thread */
  clean_thread ();
}

TEST_CASE ("T17 above the threshold: refused, counted; a longer run goes back at once", "[contract]")
{
  backend ();
  CHECK (memctx_Bypass_size == BYPASS);
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  (void) memctx_alloc (r, 100);
  const size_t held = tl_state.mem_allocated;
  const uint64_t bypassed = memctx_debug_bypass_count ();
  CHECK (memctx_bypasses (BYPASS + 1));
  CHECK_FALSE (memctx_bypasses (BYPASS));
  /* refused: NULL, no block taken -- db_private_alloc () then takes the private heap */
  CHECK (memctx_alloc (g, BYPASS + 1) == nullptr);
  CHECK (memctx_alloc (r, BYPASS + 1) == nullptr);
  CHECK (memctx_alloc (g, (size_t) 64 << 20) == nullptr);
  CHECK (tl_state.mem_allocated == held);
#if !defined (NDEBUG)
  CHECK (memctx_debug_bypass_count () == bypassed + 3);
#else
  CHECK (memctx_debug_bypass_count () == 0);
  (void) bypassed;
#endif
  /* a realloc past the threshold is refused too, the value left where it is (db_private_realloc () moves it) */
  char *v = (char *) memctx_alloc (g, 50000);
  REQUIRE (v != nullptr);
  memset (v, 7, 50000);
  CHECK (memctx_realloc (g, v, BYPASS + 1) == nullptr);
  CHECK (memctx_block_of (v)->owner == g);
  CHECK (v[49999] == 7);
  memctx_free (v);

  /* the threshold raised (the parameter allows up to 16 MiB): a 2 MiB request takes 33 slots, more than any cache
   * holds, and its release gives the run back to the system at once instead of keeping or queueing it */
  memctx_Bypass_size = (size_t) 4 << 20;
  const size_t pending0 = tl_state.pending_bytes, cached0 = tl_state.cached_bytes;
  void *big = memctx_alloc (g, (size_t) 2 << 20);
  memctx_Bypass_size = BYPASS;
  REQUIRE (big != nullptr);
  memset (big, 9, (size_t) 2 << 20);
  MEMCTX_BLOCK *bb = memctx_block_of (big);
  CHECK (bb->nslots == 33);
  CHECK (tl_state.mem_allocated == held + 33 * MEMCTX_SLOT_SIZE);
  memctx_free (big);
  CHECK (bb->kind == MEMCTX_KIND_NONE);
  CHECK (tl_state.pending_bytes == pending0);
  CHECK (tl_state.cached_bytes == cached0);
  CHECK (tl_state.mem_allocated == held);
  memctx_delete (g);
  memctx_thread_trim (&tl_state);
  clean_thread ();
}

TEST_CASE ("T18 pending runs flush past 64 MiB down to 32 MiB, oldest first", "[contract]")
{
  backend ();
  memctx_thread_final (&tl_state);
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  std::vector<void *> v;
  for (int i = 0; i < 80; i++)
    {
      v.push_back (memctx_alloc (g, BYPASS));	/* 80 runs of 17 slots */
      REQUIRE (v.back () != nullptr);
    }
  for (void *x : v)
    {
      memctx_free (x);
      CHECK (tl_state.pending_bytes <= MEMCTX_PENDING_FLUSH_BYTES);
    }
  int zeroed = 0;
  for (void *x : v)
    {
      zeroed += (memctx_block_of (x)->kind == MEMCTX_KIND_NONE) ? 1 : 0;
    }
  /* none fits the 4 slot kept cap; the 61st pending run passed 64 MiB: the oldest 31 went back, leaving 30 runs (at
   * most 32 MiB), and the last 19 frees added theirs */
  CHECK (zeroed == 31);
  for (int i = 0; i < 31; i++)
    {
      CHECK (memctx_block_of (v[i])->kind == MEMCTX_KIND_NONE);
    }
  CHECK (memctx_block_of (v[31])->kind == MEMCTX_GENERAL);
  CHECK (tl_state.pending_bytes == 49 * 17 * MEMCTX_SLOT_SIZE);
  memctx_delete (g);
  memctx_thread_trim (&tl_state);
  CHECK (tl_state.pending_bytes == 0);
  CHECK (memctx_block_of (v[79])->kind == MEMCTX_KIND_NONE);
  clean_thread ();
}

TEST_CASE ("T19 the threshold fits a context, usable size", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  void *at = memctx_alloc (g, BYPASS);
  REQUIRE (at != nullptr);
  CHECK (memctx_block_of (at)->nslots == 17);
  CHECK (memctx_usable_size (at) == 17 * MEMCTX_SLOT_SIZE - MEMCTX_LARGE_CHUNK_OFFSET - MEMCTX_CHUNK_HEADER_SIZE);
  CHECK (memctx_usable_size (at) >= BYPASS);
  memctx_free (at);

  void *s = memctx_alloc (g, 100);
  CHECK (memctx_usable_size (s) == 120);	/* the 128 byte class less its header */
  void *l = memctx_alloc (g, 20000);
  CHECK (memctx_usable_size (l) == MEMCTX_SLOT_SIZE - MEMCTX_LARGE_CHUNK_OFFSET - MEMCTX_CHUNK_HEADER_SIZE);
  char *x = (char *) memctx_alloc (r, 40);
  (void) memctx_alloc (r, 24);
  CHECK (memctx_usable_size (x) == 48 + 32);	/* up to the bump pointer: its own 48 bytes and the next 32 */
  memctx_delete (g);
  memctx_thread_trim (&tl_state);
  clean_thread ();
}

TEST_CASE ("T20 a row request whose rounding wraps is refused", "[contract]")
{
  backend ();
  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE (r != nullptr);
  char *first = (char *) memctx_alloc (r, 16);
  REQUIRE (first != nullptr);
  char *const bump = r->bump_ptr;
  char *const last = r->last_alloc;
  REQUIRE (bump < r->bump_end);

  /* SIZE_MAX - 15 .. SIZE_MAX: rounded up to 16 with one more byte, each wraps to 0 */
  for (size_t back = 1; back <= 16; back++)
    {
      INFO ("size SIZE_MAX - " << back - 1);
      CHECK (memctx_alloc (r, (size_t) 0 - back) == nullptr);
      CHECK (r->bump_ptr == bump);
      CHECK (r->last_alloc == last);
    }
  /* the first size that does not wrap is refused for its size */
  CHECK (memctx_alloc (r, (size_t) 0 - 17) == nullptr);
  CHECK (r->bump_ptr == bump);
  /* the context goes on where it was */
  CHECK ((char *) memctx_alloc (r, 16) == bump);
  memctx_delete (r);
  memctx_thread_trim (&tl_state);
  clean_thread ();
}

TEST_CASE ("T21 the slot states tell what an address is without reading it", "[contract]")
{
  backend ();
  memctx_thread_final (&tl_state);
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  void *pg = memctx_alloc (g, 100);
  void *pr = memctx_alloc (r, 100);
  void *big = memctx_alloc (g, 100000);	/* a run of two slots */
  REQUIRE ((pg && pr && big));
  MEMCTX_BLOCK *gblk = memctx_block_of (pg);

  CHECK (memctx_ptr_slot (pg) == (MEMCTX_GENERAL | MEMCTX_SLOT_HEAD));
  CHECK (memctx_ptr_slot (pr) == (MEMCTX_ROW | MEMCTX_SLOT_HEAD));
  CHECK (memctx_ptr_slot (big) == (MEMCTX_GENERAL | MEMCTX_SLOT_HEAD));
  CHECK (memctx_ptr_slot ((char *) memctx_block_of (big) + MEMCTX_SLOT_SIZE) == MEMCTX_GENERAL);	/* inside the run */
  CHECK (memctx_is_row_ptr (pr));
  CHECK_FALSE (memctx_is_row_ptr (pg));
  int local = 0;
  CHECK (memctx_ptr_slot (&local) == MEMCTX_SLOT_OUTSIDE);
  CHECK (memctx_ptr_slot (nullptr) == MEMCTX_SLOT_OUTSIDE);
  CHECK (memctx_ptr_slot (memctx_Range_end) == MEMCTX_SLOT_OUTSIDE);

  /* the header's words a free compares: the holding thread, the holding context's epoch */
  CHECK (memctx_block_thread (gblk) == &tl_state);
  CHECK (gblk->epoch == g->epoch);
  CHECK (memctx_block_of (pr)->epoch == r->epoch);
  CHECK (memctx_ptr_is_live (&tl_state, pg));
  CHECK (memctx_ptr_is_live (&tl_state, pr));

  /* a reset gives the context a new epoch, and the block it keeps follows */
  const uint32_t epoch = g->epoch;
  memctx_reset (g);
  CHECK (g->epoch != epoch);
  CHECK (gblk->epoch == g->epoch);
  CHECK (memctx_block_thread (gblk) == &tl_state);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, pg));	/* a chunk of the older epoch */

  /* released: no thread holds the blocks; a slot keeps its kind whatever becomes of its run */
  memctx_delete (g);
  memctx_delete (r);
  CHECK (memctx_block_thread (gblk) == nullptr);
  CHECK ((memctx_ptr_slot (pg) & MEMCTX_SLOT_KIND_MASK) == MEMCTX_GENERAL);
  CHECK ((memctx_ptr_slot (pr) & MEMCTX_SLOT_KIND_MASK) == MEMCTX_ROW);

  /* back to the system: the slots start no run, their kind stays */
  memctx_thread_final (&tl_state);
  CHECK (memctx_ptr_slot (pg) == MEMCTX_GENERAL);
  CHECK (memctx_ptr_slot (pr) == MEMCTX_ROW);
  CHECK (memctx_ptr_slot (big) == MEMCTX_GENERAL);
  CHECK (memctx_is_row_ptr (pr));
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, pg));
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, pr));

  /* a late free of the row value does nothing; of the GENERAL addresses it is refused and counted */
  const uint64_t refused = memctx_foreign_free_count ();
  memctx_free (pr);
  CHECK_FALSE (memctx_free_checked (&tl_state, pr));
  CHECK (memctx_foreign_free_count () == refused);
  CHECK_FALSE (memctx_free_checked (&tl_state, pg));
  memctx_free (big);
  CHECK (memctx_foreign_free_count () == refused + 2);

  /* an address in a slot the range never handed out: nothing there is readable, and nothing is read */
  char *never = memctx_Range_end - MEMCTX_SLOT_SIZE + 128;
  if (memctx_ptr_slot (never) == 0)
    {
      CHECK_FALSE (memctx_is_row_ptr (never));
      CHECK_FALSE (memctx_ptr_is_live (&tl_state, never));
      CHECK_FALSE (memctx_free_checked (&tl_state, never));
      CHECK (memctx_foreign_free_count () == refused + 3);
    }
  else
    {
      WARN ("the last slot of the range was handed out: the never-handed-out check is skipped");
    }
  clean_thread ();
}

#if !defined (NDEBUG)
TEST_CASE ("D1 debug checks", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));

  /* double free */
  char *p = (char *) memctx_alloc (g, 100);
  memctx_free (p);
  const int before = g_check_failed;
  memctx_free (p);
  CHECK (g_check_failed == before + 1);
  CHECK (g_last_check == "a double free");

  /* freed bytes past the free list link are poisoned */
  char *q = (char *) memctx_alloc (g, 200);
  memset (q, 0, 200);
  memctx_free (q);
  CHECK ((unsigned char) q[sizeof (void *)] == 0x7f);
  CHECK ((unsigned char) q[199] == 0x7f);

  /* a pointer that is no chunk */
  char *s = (char *) memctx_alloc (g, 100);
  memctx_free (s + 16);
  CHECK (g_check_failed == before + 2);

  /* rewound row bytes are poisoned */
  char *v = (char *) memctx_alloc (r, 64);
  memset (v, 0x11, 64);
  memctx_reset (r);
  CHECK ((unsigned char) v[0] == 0x7f);
  CHECK ((unsigned char) v[63] == 0x7f);

  /* a context used by a thread that does not own it */
  std::thread other ([g] ()
  {
    (void) memctx_alloc (g, 10);
  });
  other.join ();
  CHECK (g_check_failed == before + 3);
  CHECK (g_last_check == "a context used by a thread that does not own it");

  /* a request above memctx_bypass_size is refused and counted; the threshold itself is not */
  const uint64_t bypass_before = memctx_debug_bypass_count ();
  CHECK (memctx_alloc (g, BYPASS + 1) == nullptr);
  CHECK (memctx_debug_bypass_count () == bypass_before + 1);
  void *big = memctx_alloc (g, BYPASS);
  CHECK (big != nullptr);
  CHECK (memctx_debug_bypass_count () == bypass_before + 1);
  memctx_free (big);

  /* deleting the current context */
  MEMCTX *saved = memctx_thread_switch (&tl_state, r);
  CHECK (saved == nullptr);
  memctx_delete (g);
  CHECK (g_check_failed == before + 4);
  CHECK (tl_state.current == nullptr);
  clean_thread ();
}
#endif
