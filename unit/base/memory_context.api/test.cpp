/*
 * CBRD-28848 phase 1 -- memory contexts (src/base/memory_context.c, server).
 *
 * The API the executor relies on: a context tree whose reset deletes the children and calls the callbacks (latest
 * first) before releasing memory, two kinds (GENERAL size classes with an 8 byte header and a free list; ROW pointer
 * bump with no header), blocks of 8 KiB to 1 MiB taken from segments the backend maps as they are needed (the first
 * block of a context 8 KiB, each next one twice the last), a per-thread cache of released blocks capped by
 * memctx_thread_cache_size (the rest goes to the pool all threads share), and block granular accounting.  What a
 * block is and who holds it is written outside it and reached through the page map: the backend's own contract is
 * the suite memory_context.buddy.
 *
 *   T1  [contract] tree: reset deletes the children (each child's subtree first), then calls the callbacks latest
 *       first; delete does the same and leaves no live context
 *   T2  [contract] GENERAL: every pointer 16 byte aligned; a freed chunk is the next allocation of its class
 *   T3  [contract] (PR#9229 review, r4924474646) size classes by what a chunk holds: a power of two and 8 bytes
 *       (24 B .. 8,200 B, 16,392 B) in a chunk 8 bytes larger; boundaries exact; 64 bytes take 80, 8 KiB and 16 KiB
 *       a chunk of their own class
 *   T3b [contract] requests of 8 KiB and 16 KiB share blocks; when the context moves to a new block the rest of the
 *       old one is on the free lists as chunks of the largest classes that fit (all of it but less than 32 bytes) and
 *       a smaller request comes out of it; a reset drops the carved chunks; 16,393 bytes take a block of 32 KiB,
 *       64 KiB one of 128 KiB (its headers do not fit 64 KiB)
 *   T3c [contract] (self review G3-02) a ROW request takes its size rounded up to 16 bytes and no more (64 takes 64);
 *       a request of 0 bytes has an address of its own; the latest allocation grows in place by the same rounding
 *   T4  [contract] a large chunk takes a block of its own and gives it back at its free (accounting drops at once)
 *   T5  [contract] owner lookup: the head of the block of any pointer names its context, its page its kind
 *   T6  [contract] block cache: a thread keeps released blocks up to the cap, the largest of the rest go to the pool
 *       (free there, their pages still the server's); the next context takes the kept blocks first
 *   T7  [contract] address test: context pointers in, malloc/stack/NULL out; a block is aligned to its size
 *   T8  [contract] accounting: context (recursive), thread and server totals follow every block
 *   T9  [contract] ROW late free: a free after the reset, after the delete (block cached) and after the block went
 *       back to the pool and its pages to the system does nothing; a block never changes kind (a released ROW block
 *       never serves a GENERAL context)
 *   T10 [contract] realloc: GENERAL in place within the class, copy beyond; ROW in place for the latest allocation,
 *       copy (bytes up to the bump pointer) otherwise
 *   T11 [contract] ROW reset rewinds the first block: the next row gets the same address
 *   T12 [contract] embedded (memctx_init) root and a child whose MEMCTX is a chunk of its parent
 *   T14 [contract] memctx_thread_final () gives every cached block to the pool
 *   T15 [contract] two threads with their own contexts and caches, the pool shared: no interference, totals back
 *   T16 [contract] blocks up to memctx_bypass_size: the order that holds the request (200 KiB takes 256 KiB), 1 MiB
 *       with its headers a segment of its own of just its pages; the accounting counts exactly those bytes; a
 *       released block the thread keeps is the next request's of its order
 *   T17 [contract] a request above memctx_bypass_size is refused (NULL: the caller takes the existing heap), counted
 *       in a debug build; with the threshold raised, a dedicated block goes to the pool at its release
 *   T19 [contract] the threshold itself still fits a context; usable size of small, large and row values
 *   T20 [contract] (PR#9229 review, r4924474597) a ROW request within 16 bytes of SIZE_MAX, whose rounding wraps to
 *       0, is refused (NULL, the bump pointer and the latest allocation unchanged) -- on the release build's inline
 *       path as on the checked one
 *   T21 [contract] (PR#9229 review, r4924474585) the page states tell what an address is without reading it: the
 *       first page of a GENERAL or ROW block a thread holds, an inner page, a page of a block that went back to the
 *       pool (its kind stays), an address outside every segment; a late free of a row value does nothing, a late
 *       free of a GENERAL address is refused and counted
 *   T23 [contract] (PR#9229 review, r4924474677) a spike's memory goes back to the system: after its contexts are
 *       gone and the thread retired, what the pool keeps mapped with its pages is its allowance at most, and a trim
 *       of everything leaves one segment mapped; a late free of an address up there is settled without a fault; the
 *       next spike gets memory again, zeroed; 4,000 random gives and takes with trims in between never fault
 *   D1  [contract] (debug build) double free, a free of a pointer that is no chunk, a context used by another thread,
 *       deleting the current context: each detected; freed GENERAL bytes and rewound ROW bytes are poisoned (0x7f)
 *
 * Gone with the first backend (64 KiB slots in one reserved range): T13 (free runs split and coalesce -- now
 * memory_context.buddy B1/B2), T18 and T22 (the pending lists: a thread keeps nothing past its cap now).
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (a thread_local state instead of
 * the thread entry's), memctx_check_failed () (counts instead of asserting), memctx_debug_log_bypass () (no log).
 * The backend is set up once for the process: thread cache 256 KiB, bypass 1 MiB (the default).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <random>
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
size_t memctx_hook_cache_cap (void);
int memctx_hook_state (void);

/* the context that holds a pointer on this thread, NULL when none does (the page map, the block's head) */
static MEMCTX *
owner_of (const void *p)
{
  return memctx_ptr_context (&tl_state, p);
}

/* where the block an address lies in starts: of an address in a block a thread holds */
static MEMCTX_BLOCK *
block_of (const void *p)
{
  MEMCTX_UNIT *unit = memctx_unit_of (p);
  const int page = memctx_unit_page (unit, p);
  MEMCTX_HEAD *head = memctx_unit_head (unit, p, page);
  return (MEMCTX_BLOCK *) (unit->base + ((uintptr_t) (head - unit->head) << (MEMCTX_PAGE_SHIFT + 1)));
}

/* whether the block an address lies in holds one large chunk: its head says so -- such a block has no header in it */
static bool
is_large (const void *p)
{
  MEMCTX_UNIT *unit = memctx_unit_of (p);
  const int page = memctx_unit_page (unit, p);
  return ((uintptr_t) memctx_unit_head (unit, p, page)->ctx & MEMCTX_HEAD_LARGE) != 0;
}

/* the order of the block an address lies in */
static int
order_of (const void *p)
{
  return memctx_ptr_page (p) & MEMCTX_PAGE_ORDER_MASK;
}

/* whether the block a pointer lay in went back to the pool: asked of the page states -- the block itself is not
 * read (its pages may be with the system) */
static bool
went_back (const void *p)
{
  const int page = memctx_ptr_page (p);
  return page != MEMCTX_PAGE_OUTSIDE && !MEMCTX_PAGE_IS_HELD (page);
}

static MEMCTX_POOL_STATS
pool ()
{
  MEMCTX_POOL_STATS s;
  memctx_pool_stats (&s);
  return s;
}

static const size_t KIB = 1024;
static const size_t FIRST = 8 * 1024;	/* a context's first block */
static const size_t CACHE_CAP = (size_t) 256 * 1024;
static const size_t BYPASS = (size_t) 1024 * 1024;

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, CACHE_CAP, BYPASS };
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
    const size_t sizes[] = { 1, 8, 9, 24, 25, 100, 1000, 4088, 4089, 8184, 8192, 8200, 8201, 16384, 16392 };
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
  /* a class holds a power of two and 8 bytes (review r4924474646): 24, 40, 72, .. 8,200, 16,392 */
  for (int cls = 0; cls < MEMCTX_NUM_CLASSES; cls++)
    {
      const size_t cap = ((size_t) 16 << cls) + 8;
      CHECK (MEMCTX_CLASS_CAPACITY (cls) == cap);
      CHECK (MEMCTX_CLASS_SIZE (cls) == cap + MEMCTX_CHUNK_HEADER_SIZE);
      CHECK (MEMCTX_CLASS_SIZE (cls) % MEMCTX_ALIGN == 0);
      CHECK (memctx_size_class (cap) == cls);
      CHECK (memctx_size_class ((size_t) 16 << cls) == cls);	/* the power of two itself */
      if (cls > 0)
	{
	  CHECK (memctx_size_class (((size_t) 8 << cls) + 9) == cls);	/* the smallest request of the class */
	  CHECK (memctx_size_class (((size_t) 8 << cls) + 8) == cls - 1);
	}
    }
  CHECK (memctx_size_class (0) == 0);
  CHECK (memctx_size_class (1) == 0);
  CHECK (MEMCTX_MAX_SMALL == 16392);
  /* what the classes of 2^k bytes header included did with these: 64 -> 128, 4,096 -> 8,192, 8,192 and 16,384 -> a
   * block of 64 KiB each */
  CHECK (MEMCTX_CLASS_SIZE (memctx_size_class (64)) == 80);
  CHECK (MEMCTX_CLASS_SIZE (memctx_size_class (4096)) == 4112);
  CHECK (MEMCTX_CLASS_SIZE (memctx_size_class (8192)) == 8208);
  CHECK (MEMCTX_CLASS_SIZE (memctx_size_class (16384)) == 16400);
}

TEST_CASE ("T3b requests of 8 KiB and 16 KiB share blocks, and a block's rest is reused", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  REQUIRE (memctx_mem_allocated (g, false) == FIRST);

  /* a page of 16 KiB does not fit the first block (8 KiB): the next block is the order that holds it, 32 KiB, and
   * the rest of the first one -- 8,192 - 64 (block header) - 240 (the MEMCTX, rounded) -- becomes free chunks */
  const size_t rest0 = (size_t) (g->bump_end - g->bump_ptr);
  const MEMCTX_BLOCK *first = block_of (g);
  char *p16[3];
  p16[0] = (char *) memctx_alloc (g, 16384);
  REQUIRE (p16[0] != nullptr);
  CHECK (block_of (p16[0]) != first);
  CHECK (order_of (p16[0]) == 3);
  CHECK (memctx_mem_allocated (g, false) == FIRST + 32 * KIB);
  CHECK (memctx_usable_size (p16[0]) == 16392);
  size_t carved = 0;
  for (int cls = 0; cls < MEMCTX_NUM_CLASSES; cls++)
    {
      for (void *f = g->freelist[cls]; f != nullptr; f = *(void **) f)
	{
	  CHECK (block_of (f) == first);
	  carved += MEMCTX_CLASS_SIZE (cls);
	}
    }
  CHECK (carved <= rest0);
  CHECK (rest0 - carved < MEMCTX_CLASS_SIZE (0));	/* all of it but less than the smallest chunk */
  /* a request of 4 KiB comes out of the first block's rest, not out of the new block */
  char *p4 = (char *) memctx_alloc (g, 4096);
  REQUIRE (p4 != nullptr);
  CHECK (block_of (p4) == first);
  memset (p4, 0x04, 4096);
  /* and frees as any chunk: back on its class's list, taken again */
  memctx_free (p4);
  CHECK (memctx_alloc (g, 4000) == p4);

  /* the next pages share blocks: the second does not fit the 32 KiB block's rest, and the block after it is twice
   * as large (64 KiB) and holds three */
  memset (p16[0], 0x16, 16384);
  p16[1] = (char *) memctx_alloc (g, 16384);
  p16[2] = (char *) memctx_alloc (g, 16384);
  REQUIRE ((p16[1] != nullptr && p16[2] != nullptr));
  CHECK (order_of (p16[1]) == 4);
  CHECK (block_of (p16[2]) == block_of (p16[1]));
  CHECK (p16[2] - p16[1] == 16400);
  CHECK (memctx_mem_allocated (g, false) == FIRST + 32 * KIB + 64 * KIB);
  memset (p16[1], 0x17, 16384);
  CHECK (p16[0][16383] == 0x16);
  /* pages of 8 KiB: 28 of them (230 KiB) in the blocks that follow -- 128 KiB, 256 KiB -- and the rests carved on the
   * way; each took a block of 64 KiB of its own with the first backend's classes */
  const size_t before = memctx_mem_allocated (g, false);
  for (int i = 0; i < 28; i++)
    {
      REQUIRE (memctx_alloc (g, 8192) != nullptr);
    }
  CHECK (memctx_mem_allocated (g, false) <= before + 128 * KIB + 256 * KIB);
  /* above the last class: a block of its own, of the order that holds the chunk -- the chunk is the whole block */
  void *big = memctx_alloc (g, 16393);
  REQUIRE (big != nullptr);
  CHECK (is_large (big));
  CHECK ((void *) block_of (big) == big);
  CHECK (order_of (big) == 3);
  void *slot64 = memctx_alloc (g, 65536);
  REQUIRE (slot64 != nullptr);
  CHECK (order_of (slot64) == 4);	/* 64 KiB in a block of 64 KiB: no header takes any of it */
#if !defined (NDEBUG)
  const int failed = g_check_failed.load ();
#endif
  memctx_reset (g);		/* the carved chunks go with the lists */
  for (int cls = 0; cls < MEMCTX_NUM_CLASSES; cls++)
    {
      CHECK (g->freelist[cls] == nullptr);
    }
  CHECK (memctx_mem_allocated (g, false) == FIRST);
  /* the growth starts over from the block the reset keeps */
  CHECK (memctx_alloc (g, 16384) != nullptr);
  CHECK (memctx_mem_allocated (g, false) == FIRST + 32 * KIB);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == failed);
#endif
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T3c a ROW request takes its size rounded up to 16 bytes and no more", "[contract]")
{
  backend ();
  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE (r != nullptr);
  /* self review G3-02: (size | 1) rounded up took 16 bytes more for every multiple of 16 (64 -> 80) */
  const size_t sizes[] = { 16, 32, 64, 1, 15, 17, 48, 4096 };
  const size_t takes[] = { 16, 32, 64, 16, 16, 32, 48, 4096 };
  char *prev = (char *) memctx_alloc (r, 16);
  REQUIRE (prev != nullptr);
  for (size_t i = 0; i < sizeof (sizes) / sizeof (sizes[0]); i++)
    {
      char *p = (char *) memctx_alloc (r, sizes[i]);
      REQUIRE (p != nullptr);
      CHECK (((uintptr_t) p % MEMCTX_ALIGN) == 0);
      char *next = (char *) memctx_alloc (r, 16);
      CHECK ((size_t) (next - p) == takes[i]);
      prev = next;
    }
  /* a request of 0 bytes still has an address of its own */
  char *z1 = (char *) memctx_alloc (r, 0);
  char *z2 = (char *) memctx_alloc (r, 0);
  char *after = (char *) memctx_alloc (r, 16);
  REQUIRE ((z1 != nullptr && z2 != nullptr && after != nullptr));
  CHECK (z1 != z2);
  CHECK (z2 != after);
  CHECK (z1 != prev);
  /* the latest allocation grows in place by the same rounding */
  char *last = (char *) memctx_alloc (r, 64);
  memset (last, 0x5a, 64);
  CHECK (memctx_realloc (r, last, 128) == last);
  char *follow = (char *) memctx_alloc (r, 16);
  CHECK ((size_t) (follow - last) == 128);
  memctx_delete (r);
  clean_thread ();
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
  CHECK (is_large (big));
  CHECK (order_of (big) == 5);	/* 100 KiB: 128 KiB */
  CHECK (memctx_usable_size (big) == 128 * KIB);
  CHECK ((void *) block_of (big) == big);	/* the chunk is the block, from its first byte */
  CHECK (((uintptr_t) big % (128 * KIB)) == 0);	/* aligned to its size */
  CHECK (owner_of (big) == g);
  CHECK (owner_of ((char *) big + 4096) == nullptr);	/* no other address in it is a chunk */
  CHECK (memctx_mem_allocated (g, false) == before + 128 * KIB);
  CHECK (memctx_server_mem_allocated () == server_before + 128 * KIB);
  memctx_free (big);
  CHECK (memctx_mem_allocated (g, false) == before);
  CHECK (memctx_server_mem_allocated () == server_before);
  CHECK (owner_of (big) == nullptr);

  /* a request of a power of two takes the block of its own size: no header in the block, none before the chunk
   * (with them 64 KiB took 128 KiB); one byte more takes the next */
  std::vector<char *> held;
  size_t sum = 0;
  for (int o = 3; o <= MEMCTX_MAX_ORDER; o++)
    {
      const size_t size = MEMCTX_PAGE_SIZE << o;
      char *p = (char *) memctx_alloc (g, size);
      REQUIRE (p != nullptr);
      CHECK (order_of (p) == o);
      CHECK (((uintptr_t) p % size) == 0);
      CHECK (memctx_usable_size (p) == size);
      memset (p, 0x40 + o, size);	/* all of it is the caller's */
      held.push_back (p);
      sum += size;
    }
  CHECK (memctx_mem_allocated (g, false) == before + sum);
  CHECK (memctx_server_mem_allocated () == server_before + sum);
  for (int o = 3; o <= MEMCTX_MAX_ORDER; o++)
    {
      char *p = held[o - 3];
      CHECK ((p[0] == 0x40 + o && p[(MEMCTX_PAGE_SIZE << o) - 1] == 0x40 + o));
      CHECK (owner_of (p) == g);
    }
  char *more = (char *) memctx_alloc (g, 32 * KIB + 1);
  REQUIRE (more != nullptr);
  CHECK (order_of (more) == 4);
  /* freed in any order, and the rest by the reset: every block goes back */
  memctx_free (held[2]);
  memctx_free (held[0]);
  memctx_free (more);
  CHECK (memctx_mem_allocated (g, false) == before + sum - 128 * KIB - 32 * KIB);
  memctx_reset (g);
  CHECK (memctx_server_mem_allocated () == server_before);
  for (char *p:held)
    {
      CHECK (owner_of (p) == nullptr);
    }
#if defined (NDEBUG)
  /* a late free of one of them, its block in the thread's cache or the pool: refused, nothing read */
  const uint64_t refused = memctx_foreign_free_count ();
  memctx_free (held[1]);
  CHECK (memctx_foreign_free_count () == refused + 1);
#endif
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T5 owner and kind from the block's head and page", "[contract]")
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
      CHECK (owner_of (pg) == g);
      CHECK (block_of (pg)->kind == MEMCTX_GENERAL);
      CHECK ((memctx_ptr_page (pg) & MEMCTX_PAGE_ROW) == 0);
      CHECK (owner_of (pr) == r);
      CHECK (block_of (pr)->kind == MEMCTX_ROW);
      CHECK ((memctx_ptr_page (pr) & MEMCTX_PAGE_ROW) != 0);
      CHECK (block_of (pr)->head->owner == &tl_state);
      CHECK (memctx_is_row_ptr (pr));
      CHECK_FALSE (memctx_is_row_ptr (pg));
    }
  memctx_delete (g);
  clean_thread ();
}

TEST_CASE ("T6 block cache cap, and the rest to the pool", "[contract]")
{
  backend ();
  REQUIRE (memctx_hook_cache_cap () == CACHE_CAP);
  /* start from an empty cache */
  memctx_thread_final (&tl_state);
  REQUIRE (tl_state.cached_bytes == 0);

  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE (r != nullptr);
  std::vector<MEMCTX_BLOCK *> blocks;
  size_t total = 0;
  for (int i = 0; i < 60; i++)
    {
      /* 16,000 byte rows: blocks of 16, 32 .. 512 KiB after the context's own 8 KiB, which holds none */
      void *p = memctx_alloc (r, 16000);
      REQUIRE (p != nullptr);
      memset (p, 2, 16000);
      if (blocks.empty () || blocks.back () != block_of (p))
	{
	  blocks.push_back (block_of (p));
	  total += blocks.back ()->bytes;
	}
    }
  REQUIRE (blocks.size () == 6);	/* 16 + 32 + 64 + 128 + 256 + 512 KiB */
  REQUIRE (memctx_mem_allocated (r, false) == FIRST + total);
  total += FIRST;
  const size_t cached_server_before = memctx_server_mem_cached ();
  const MEMCTX_POOL_STATS p0 = pool ();
  memctx_delete (r);
  /* no system call on the free path: every block is still the server's, kept by the thread up to its cap (the
   * largest went to the pool as the cap was passed, down to half of it) or free in the pool */
  CHECK (tl_state.cached_bytes <= CACHE_CAP);
  CHECK (tl_state.cached_bytes > 0);
  CHECK (tl_state.pool_dirty);
  CHECK (memctx_server_mem_cached () == cached_server_before + total);
  const MEMCTX_POOL_STATS p1 = pool ();
  CHECK (p1.free_bytes == p0.free_bytes + total - tl_state.cached_bytes);
  CHECK (p1.resident_bytes == p0.resident_bytes + total - tl_state.cached_bytes);
  CHECK (p1.unmaps == p0.unmaps);
  int in_pool = 0, kept = 0;
  for (MEMCTX_BLOCK * b:blocks)
    {
      if (went_back (b))
	{
	  in_pool++;
	}
      else
	{
	  kept++;
	  CHECK (MEMCTX_ATOMIC_LOAD (&b->head->owner) == nullptr);	/* held by the thread, by no context */
	}
    }
  CHECK (in_pool >= 2);		/* the 512 KiB and the 256 KiB blocks at least */
  CHECK (went_back (blocks.back ()));
  CHECK (kept >= 1);

  /* the next ROW context takes a kept block first: nothing leaves the pool */
  const size_t cached = tl_state.cached_bytes;
  MEMCTX *r2 = memctx_create (nullptr, "r2", MEMCTX_ROW, nullptr);
  REQUIRE (r2 != nullptr);
  CHECK (tl_state.cached_bytes == cached - FIRST);
  CHECK (pool ().free_bytes == p1.free_bytes);
  memctx_delete (r2);
  /* the end of the query: the pool keeps its allowance (16 MiB), the thread what it kept */
  memctx_thread_trim (&tl_state);
  CHECK_FALSE (tl_state.pool_dirty);
  CHECK (tl_state.cached_bytes == cached);
  clean_thread ();
}

TEST_CASE ("T7 address test", "[contract]")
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
  CHECK_FALSE (memctx_owns_ptr ((void *) UINTPTR_MAX));
  /* the context's first block: 8 KiB, aligned to its size, the MEMCTX right after its header */
  CHECK (((uintptr_t) block_of (g) % FIRST) == 0);
  CHECK ((char *) g == (char *) block_of (g) + MEMCTX_BLOCK_HEADER_SIZE);
  CHECK (block_of (p) == block_of (g));
  CHECK (memctx_owns_ptr ((char *) block_of (g) + FIRST - 1));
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
  /* root holds g's MEMCTX, g holds r's: 8 KiB each */
  CHECK (memctx_mem_allocated (&root, false) == FIRST);
  CHECK (memctx_mem_allocated (g, false) == FIRST);
  (void) memctx_alloc (r, 30000);	/* the first allocation: a normal block of the order that holds it, kept by the resets */
  CHECK (r->keeper != nullptr);
  CHECK (memctx_mem_allocated (r, false) == 32 * KIB);
  for (int i = 0; i < 4; i++)
    {
      (void) memctx_alloc (r, 10000);	/* none fits the 2,704 bytes left: a second block, twice the first (64 KiB) */
    }
  CHECK (memctx_mem_allocated (r, false) == 32 * KIB + 64 * KIB);
  (void) memctx_alloc (r, 60000);	/* above MEMCTX_ROW_MAX_BUMP, more than the block has left: a block of its own */
  (void) memctx_alloc (g, 20 * 1024);	/* a large chunk: a block of its own (32 KiB) */
  CHECK (memctx_mem_allocated (r, false) == 32 * KIB + 64 * KIB + 64 * KIB);
  CHECK (memctx_mem_allocated (g, false) == FIRST + 32 * KIB);
  CHECK (memctx_mem_allocated (&root, true) == 2 * FIRST + 192 * KIB);
  CHECK (tl_state.mem_allocated == 2 * FIRST + 192 * KIB);
  CHECK (memctx_server_mem_allocated () == server0 + 2 * FIRST + 192 * KIB);
  memctx_reset (r);
  CHECK (memctx_mem_allocated (r, false) == 32 * KIB);	/* the first block stays */
  CHECK (memctx_mem_allocated (&root, true) == 2 * FIRST + 64 * KIB);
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
  MEMCTX_BLOCK *rblk = block_of (p);
  const uint64_t refused = memctx_foreign_free_count ();
  memctx_reset (r);
  char *bump = r->bump_ptr;
  memctx_free (p);		/* after the reset */
  CHECK (r->bump_ptr == bump);
  memctx_delete (&root);	/* the ROW block goes to the cache */
  CHECK (memctx_is_row_ptr (p));
  CHECK (owner_of (p) == nullptr);
  memctx_free (p);		/* after the delete */

  /* a GENERAL context never takes the cached ROW block */
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  void *q = memctx_alloc (g, 10);
  CHECK (block_of (q) != rblk);
  CHECK (block_of (g) != rblk);
  MEMCTX_BLOCK *gblk = block_of (g);
  memctx_delete (g);		/* its GENERAL block goes to the cache */
  CHECK_FALSE (memctx_is_row_ptr (gblk));

  /* nor does a ROW context take a cached GENERAL block (a late free of a row value there would be taken for a
   * chunk's) */
  MEMCTX *r2 = memctx_create (nullptr, "r2", MEMCTX_ROW, nullptr);
  REQUIRE (r2 != nullptr);
  CHECK (block_of (r2) != gblk);
  CHECK (memctx_is_row_ptr (r2));
  CHECK_FALSE (memctx_is_row_ptr (gblk));
  memctx_delete (r2);

  /* after the block went back to the pool and its pages to the system: the free still does nothing */
  memctx_thread_final (&tl_state);
  (void) memctx_pool_trim (0);
  memctx_thread_trim_slow (&tl_state);
  CHECK (went_back (rblk));
  CHECK (memctx_is_row_ptr (p));
  memctx_free (p);
  CHECK_FALSE (memctx_free_checked (&tl_state, p));
  CHECK (memctx_foreign_free_count () == refused);
  /* a realloc of it is refused, though: there is no value to resize */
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
  CHECK (is_large (big));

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
  CHECK (owner_of (child) == &root);
  memctx_delete (child);
  /* the MEMCTX chunk went back to the parent's free list */
  CHECK (memctx_alloc (&root, sizeof (MEMCTX)) == (void *) child);
  memctx_delete (&root);
  CHECK_FALSE (memctx_init (&root, nullptr, "bad", (MEMCTX_KIND) 7, nullptr) == NO_ERROR);
  clean_thread ();
}

TEST_CASE ("T14 thread final gives the cache to the pool", "[contract]")
{
  backend ();
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  (void) memctx_alloc (g, 8000);
  (void) memctx_alloc (g, 8000);
  memctx_delete (g);
  CHECK (tl_state.cached_bytes > 0);
  const size_t mine = tl_state.cached_bytes;
  const MEMCTX_POOL_STATS p0 = pool ();
  memctx_thread_final (&tl_state);
  CHECK (tl_state.cached_bytes == 0);
  CHECK (tl_state.free_size == 0);	/* the thread remembers no block of its own either */
  /* in the pool now, free */
  CHECK (pool ().free_bytes == p0.free_bytes + mine);
  CHECK (pool ().mapped_bytes == pool ().free_bytes);	/* nothing is held anywhere */
  for (int k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      for (int n = 0; n <= MEMCTX_MAX_ORDER; n++)
	{
	  CHECK (tl_state.cache[k][n] == nullptr);
	}
    }
}

TEST_CASE ("T15 two threads, own contexts, shared pool", "[contract]")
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
	if (v == nullptr || c == nullptr || owner_of (v) != r || owner_of (c) != &root)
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

TEST_CASE ("T16 blocks up to the threshold: the order that holds the request, exact accounting, reuse", "[contract]")
{
  backend ();
  memctx_thread_final (&tl_state);
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (g, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  (void) memctx_alloc (r, 100);	/* r's first block: the keeper, so the large ROW request below takes its own */
  const size_t g0 = memctx_mem_allocated (g, false), r0 = memctx_mem_allocated (r, false);
  const size_t thread0 = tl_state.mem_allocated, server0 = memctx_server_mem_allocated ();

  /* 200 KiB: a block of 256 KiB */
  void *m = memctx_alloc (g, (size_t) 200 << 10);
  REQUIRE (m != nullptr);
  CHECK (order_of (m) == 6);
  CHECK (memctx_mem_allocated (g, false) == g0 + 256 * KIB);
  /* 1 MiB, the threshold: the largest block, all of it the chunk's.  One byte more is the private heap's; with the
   * threshold raised it takes a segment of its own, of just its pages */
  const size_t own = BYPASS + MEMCTX_PAGE_SIZE;
  void *top = memctx_alloc (g, BYPASS);
  REQUIRE (top != nullptr);
  memset (top, 3, BYPASS);
  CHECK (order_of (top) == MEMCTX_MAX_ORDER);
  CHECK (memctx_usable_size (top) == BYPASS);
  memctx_free (top);
  CHECK (memctx_mem_allocated (g, false) == g0 + 256 * KIB);
  memctx_Bypass_size = 2 * BYPASS;
  void *a = memctx_alloc (g, BYPASS + 1);
  memctx_Bypass_size = BYPASS;
  REQUIRE (a != nullptr);
  memset (a, 3, BYPASS + 1);
  CHECK (order_of (a) == MEMCTX_ORDER_DEDICATED);
  CHECK (memctx_usable_size (a) == own);
  CHECK (memctx_mem_allocated (g, false) == g0 + 256 * KIB + own);
  /* a ROW request of 1 MiB: 64 + 1 MiB, a segment of the ROW kind */
  void *ra = memctx_alloc (r, BYPASS);
  REQUIRE (ra != nullptr);
  CHECK (order_of (ra) == MEMCTX_ORDER_DEDICATED);
  CHECK (block_of (ra)->kind == MEMCTX_ROW);
  CHECK (memctx_is_row_ptr (ra));
  CHECK (memctx_is_row_ptr ((char *) ra + BYPASS - 1));
  CHECK (block_of (ra) != block_of (a));
  CHECK (memctx_mem_allocated (r, false) == r0 + own);
  /* the thread and the server count the blocks' bytes, nothing more */
  CHECK (tl_state.mem_allocated == thread0 + 256 * KIB + 2 * own);
  CHECK (memctx_server_mem_allocated () == server0 + 256 * KIB + 2 * own);

  /* released: a dedicated block is not the thread's to keep -- it waits in the pool, still mapped */
  const size_t cached0 = tl_state.cached_bytes;
  const MEMCTX_POOL_STATS p0 = pool ();
  memctx_free (a);
  CHECK (tl_state.cached_bytes == cached0);
  CHECK (went_back (a));
  CHECK (pool ().resident_bytes == p0.resident_bytes + own);
  CHECK (memctx_mem_allocated (g, false) == g0 + 256 * KIB);
  /* a request of the same pages takes it back */
  memctx_Bypass_size = 2 * BYPASS;
  void *b = memctx_alloc (g, BYPASS + 4000);
  memctx_Bypass_size = BYPASS;
  CHECK (b == a);
  CHECK (pool ().resident_bytes == p0.resident_bytes);
  CHECK (pool ().maps == p0.maps);
  memctx_free (b);
  /* a buddy block the thread keeps is the next request's of its order */
  memctx_free (m);
  CHECK (tl_state.cached_bytes == cached0 + 256 * KIB);
  void *m2 = memctx_alloc (g, (size_t) 150 << 10);
  CHECK (m2 == m);
  CHECK (tl_state.cached_bytes == cached0);
  memctx_free (m2);
  memctx_delete (g);
  /* the end of the query: the dedicated segments are retired, the GENERAL one and the ROW one alike -- their memory
   * goes back to the system, their addresses stay the backend's and of their kind */
  memctx_thread_trim (&tl_state);
  CHECK ((memctx_ptr_page (a) & MEMCTX_PAGE_STATE_MASK) == MEMCTX_PAGE_DEAD);
  CHECK ((memctx_ptr_page (ra) & MEMCTX_PAGE_STATE_MASK) == MEMCTX_PAGE_DEAD);
  CHECK (memctx_is_row_ptr (ra));
  CHECK (memctx_server_mem_allocated () == server0 - thread0);	/* g and r held every block of the thread */
  clean_thread ();
}

TEST_CASE ("T17 above the threshold: refused, counted; a dedicated block goes to the pool at once", "[contract]")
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
  CHECK (owner_of (v) == g);
  CHECK (v[49999] == 7);
  memctx_free (v);

  /* the threshold raised (the parameter allows up to 16 MiB): a 2 MiB request takes a segment of its own, and its
   * release gives it to the pool at once -- the thread keeps none of it */
  memctx_Bypass_size = (size_t) 4 << 20;
  const size_t cached0 = tl_state.cached_bytes;
  const MEMCTX_POOL_STATS p0 = pool ();
  void *big = memctx_alloc (g, (size_t) 2 << 20);
  memctx_Bypass_size = BYPASS;
  REQUIRE (big != nullptr);
  memset (big, 9, (size_t) 2 << 20);
  CHECK (order_of (big) == MEMCTX_ORDER_DEDICATED);
  const size_t own = (size_t) 2 << 20;	/* just its pages: nothing of the segment is a header */
  CHECK (tl_state.mem_allocated == held + own);
  CHECK (pool ().dedicated == p0.dedicated + 1);
  memctx_free (big);
  CHECK (went_back (big));
  CHECK (tl_state.cached_bytes == cached0);
  CHECK (tl_state.mem_allocated == held);
  memctx_delete (g);
  memctx_thread_trim (&tl_state);
  CHECK (pool ().dedicated == p0.dedicated);	/* retired at the trim: no memory, the address kept */
  CHECK ((memctx_ptr_page (big) & MEMCTX_PAGE_STATE_MASK) == MEMCTX_PAGE_DEAD);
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
  CHECK (order_of (at) == MEMCTX_MAX_ORDER);
  CHECK (memctx_usable_size (at) == BYPASS);
  memctx_free (at);

  void *s = memctx_alloc (g, 100);
  CHECK (memctx_usable_size (s) == 136);	/* the class that holds 128 bytes and 8 more */
  void *l = memctx_alloc (g, 20000);
  CHECK (memctx_usable_size (l) == 32 * KIB);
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

TEST_CASE ("T21 the page states tell what an address is without reading it", "[contract]")
{
  backend ();
  memctx_thread_final (&tl_state);
  MEMCTX *g = memctx_create (nullptr, "g", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (nullptr, "r", MEMCTX_ROW, nullptr);
  REQUIRE ((g && r));
  void *pg = memctx_alloc (g, 100);
  void *pr = memctx_alloc (r, 100);
  void *big = memctx_alloc (g, 100000);	/* a block of 128 KiB */
  REQUIRE ((pg && pr && big));
  MEMCTX_BLOCK *gblk = block_of (pg);
  const int HEAD = MEMCTX_PAGE_HEAD, INNER = MEMCTX_PAGE_INNER, STATE = MEMCTX_PAGE_STATE_MASK;

  CHECK (memctx_ptr_page (pg) == (HEAD | 1));
  CHECK (memctx_ptr_page (pr) == (MEMCTX_PAGE_ROW | HEAD | 1));
  CHECK (memctx_ptr_page (big) == (HEAD | 5));
  CHECK (memctx_ptr_page ((char *) big + 70000) == (INNER | 5));	/* inside the block */
  CHECK (memctx_ptr_page ((char *) gblk + 4096) == (INNER | 1));
  CHECK (memctx_is_row_ptr (pr));
  CHECK_FALSE (memctx_is_row_ptr (pg));
  int local = 0;
  CHECK (memctx_ptr_page (&local) == MEMCTX_PAGE_OUTSIDE);
  CHECK (memctx_ptr_page (nullptr) == MEMCTX_PAGE_OUTSIDE);

  /* the head's words a free compares: the holding thread, and the context it then reads the epoch of */
  CHECK (MEMCTX_ATOMIC_LOAD (&gblk->head->owner) == &tl_state);
  CHECK (gblk->head->ctx == g);
  CHECK (block_of (pr)->head->ctx == r);
  CHECK (memctx_ptr_is_live (&tl_state, pg));
  CHECK (memctx_ptr_is_live (&tl_state, pr));
  /* an address inside the large chunk is not the chunk: not live, whatever its bytes are */
  memset (big, 0, 100000);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, (char *) big + 70000));

  /* a reset gives the context a new epoch: a chunk of the older one is not live, though its block is still held */
  const uint32_t epoch = g->epoch;
  memctx_reset (g);
  CHECK (g->epoch != epoch);
  CHECK (MEMCTX_ATOMIC_LOAD (&gblk->head->owner) == &tl_state);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, pg));

  /* released: the thread holds the blocks in its cache, no context does; a page keeps its kind */
  memctx_delete (g);
  memctx_delete (r);
  CHECK (MEMCTX_ATOMIC_LOAD (&gblk->head->owner) == nullptr);
  CHECK ((memctx_ptr_page (pg) & STATE) == HEAD);
  CHECK ((memctx_ptr_page (pr) & MEMCTX_PAGE_ROW) != 0);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, pg));
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, pr));

  /* to the pool: no page of them is held, their kind stays */
  memctx_thread_final (&tl_state);
  CHECK (went_back (pg));
  CHECK (went_back (pr));
  CHECK (went_back (big));
  CHECK (went_back ((char *) big + 70000));
  CHECK ((memctx_ptr_page (pg) & MEMCTX_PAGE_ROW) == 0);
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

  /* an address no segment holds: nothing there is the backend's, and nothing is read */
  char *never = (char *) ((uintptr_t) 0x7f0000000000ULL - 4096 + 128);
  if (memctx_ptr_page (never) == MEMCTX_PAGE_OUTSIDE)
    {
      CHECK_FALSE (memctx_is_row_ptr (never));
      CHECK_FALSE (memctx_ptr_is_live (&tl_state, never));
      CHECK_FALSE (memctx_free_checked (&tl_state, never));
      CHECK (memctx_foreign_free_count () == refused + 3);
    }
  clean_thread ();
}

TEST_CASE ("T23 a spike's memory goes back to the system, and comes again when asked", "[contract]")
{
  /* review r4924474677: what the range made writable stayed so (the commit count and the core dump at their
   * highest) however idle the server became */
  backend ();
  memctx_thread_final (&tl_state);
  (void) memctx_pool_trim (0);
  memctx_thread_trim_slow (&tl_state);
  const MEMCTX_POOL_STATS idle = pool ();
  MEMCTX *low = memctx_create (nullptr, "low", MEMCTX_GENERAL, nullptr);
  MEMCTX *g = memctx_create (nullptr, "spike", MEMCTX_GENERAL, nullptr);
  MEMCTX *r = memctx_create (nullptr, "spike_row", MEMCTX_ROW, nullptr);
  REQUIRE ((low != nullptr && g != nullptr && r != nullptr));

  /* a spike: 96 MiB of GENERAL blocks and 32 MiB of ROW blocks, all written */
  std::vector<char *> runs;
  for (int i = 0; i < 96; i++)
    {
      char *p = (char *) memctx_alloc (g, BYPASS - 4096);
      REQUIRE (p != nullptr);
      memset (p, 0x33, BYPASS - 4096);
      runs.push_back (p);
    }
  std::vector<char *> rows;
  for (int i = 0; i < 2048; i++)
    {
      char *p = (char *) memctx_alloc (r, 16000);
      REQUIRE (p != nullptr);
      p[0] = 'r';
      rows.push_back (p);
    }
  const MEMCTX_POOL_STATS high = pool ();
  CHECK (high.mapped_bytes >= idle.mapped_bytes + ((size_t) 100 << 20));
  char *top_general = runs.back ();
  char *top_row = rows.back ();

  /* the spike ends: the contexts go, and the query's end gives back what the pool has free past its allowance */
  memctx_delete (g);
  memctx_delete (r);
  memctx_thread_trim (&tl_state);
  CHECK (pool ().resident_bytes <= (size_t) 16 << 20);
  CHECK (tl_state.cached_bytes <= CACHE_CAP);
  /* the thread's entry goes back to its pool (an idle worker retires): its cache goes to the pool too */
  memctx_thread_release (&tl_state);
  const MEMCTX_POOL_STATS low_tide = pool ();
  CHECK (low_tide.resident_bytes <= (size_t) 16 << 20);
  /* the segments left with nothing of the server's are retired, GENERAL and ROW alike: their memory and their place
   * in the commit count go, their addresses stay (no address goes back to the system) */
  CHECK (low_tide.retires > high.retires);
  CHECK (low_tide.unmaps == high.unmaps);
  CHECK (low_tide.mapped_bytes < high.mapped_bytes);
  CHECK (low_tide.mapped_bytes + low_tide.retired_bytes == high.mapped_bytes + high.retired_bytes);
  /* everything given back: one segment of each kind stays mapped */
  (void) memctx_pool_trim (0);
  memctx_thread_trim_slow (&tl_state);
  CHECK (pool ().resident_bytes == 0);

  /* a late free of a value up there is settled by the page map and the page states: nothing is read (nothing may
   * be mapped there to read any more) */
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed.load ();
  memctx_free (top_row);	/* a row value: nothing to do */
  CHECK (memctx_is_row_ptr (top_row));
  CHECK (memctx_foreign_free_count () == refused);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, top_general));
  CHECK_FALSE (memctx_free_checked (&tl_state, top_general));	/* a GENERAL address: refused, counted */
  CHECK (memctx_realloc_ptr (top_general, 64) == nullptr);
  CHECK (memctx_foreign_free_count () == refused + 2);
#if !defined (NDEBUG)
  CHECK (g_check_failed.load () == checks + 2);
#else
  CHECK (g_check_failed.load () == checks);
#endif

  /* the next spike gets memory again, and it reads zero */
  g = memctx_create (nullptr, "spike2", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  size_t nonzero = 0;
  runs.clear ();
  for (int i = 0; i < 96; i++)
    {
      char *p = (char *) memctx_alloc (g, BYPASS - 4096);
      REQUIRE (p != nullptr);
      nonzero += (p[0] != 0) + (p[BYPASS - 4097] != 0);
      memset (p, 0x44, BYPASS - 4096);
      runs.push_back (p);
    }
  CHECK (pool ().mapped_bytes > low_tide.mapped_bytes);
  CHECK (nonzero == 0);

  /* give and take at random, with trims in between: a block a thread holds never loses its memory (a write to one
   * that did would end the test, or lose its bytes) */
  std::mt19937 rng (4924474677u);
  MEMCTX *rr = memctx_create (nullptr, "mix_row", MEMCTX_ROW, nullptr);
  REQUIRE (rr != nullptr);
  std::vector<size_t> sizes (runs.size (), BYPASS - 4096);
  for (char *p:runs)
    {
      p[0] = 2;
      p[BYPASS - 4097] = 3;
    }
  for (int step = 0; step < 4000; step++)
    {
      const unsigned what = rng () % 100;
      if (what < 40 && !runs.empty ())
	{
	  const size_t i = rng () % runs.size ();
	  REQUIRE ((runs[i][0] == 2 && runs[i][sizes[i] - 1] == 3));
	  memctx_free (runs[i]);
	  runs[i] = runs.back ();
	  sizes[i] = sizes.back ();
	  runs.pop_back ();
	  sizes.pop_back ();
	}
      else if (what < 75)
	{
	  const size_t size = (size_t) 20000 + rng () % (BYPASS - 20000);
	  char *p = (char *) memctx_alloc (g, size);
	  if (p != nullptr)
	    {
	      p[0] = 2;
	      p[size - 1] = 3;
	      runs.push_back (p);
	      sizes.push_back (size);
	    }
	}
      else if (what < 90)
	{
	  char *p = (char *) memctx_alloc (rr, 30000);
	  if (p != nullptr)
	    {
	      memset (p, 4, 30000);
	    }
	}
      else if (what < 95)
	{
	  memctx_reset (rr);
	}
      else if (what < 98)
	{
	  memctx_thread_trim (&tl_state);
	}
      else
	{
	  (void) memctx_pool_trim (0);
	  memctx_thread_trim_slow (&tl_state);
	}
    }
  for (size_t i = 0; i < runs.size (); i++)
    {
      CHECK ((runs[i][0] == 2 && runs[i][sizes[i] - 1] == 3));	/* every block still held kept its bytes */
    }
  memctx_delete (rr);
  memctx_delete (g);
  char *l = (char *) memctx_alloc (low, 100);
  REQUIRE (l != nullptr);
  l[0] = 1;
  memctx_delete (low);
  memctx_thread_final (&tl_state);
  (void) memctx_pool_trim (0);
  memctx_thread_trim_slow (&tl_state);
  /* nothing held: nothing of the server's is left in the pool */
  CHECK (pool ().resident_bytes == 0);
  /* (a ROW segment of its own, T16's, stays mapped whatever happens: it was there before the spike too) */
  CHECK (pool ().mapped_bytes - pool ().free_bytes == idle.mapped_bytes - idle.free_bytes);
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
