/*
 * CBRD-28848 -- the backend of the memory contexts after the PR#9229 redesign (src/base/memory_context.c, server):
 * segments mapped as they are needed, a buddy system inside them, what a block is written outside it, and the page
 * map that leads there from any address.
 *
 *   B1  [contract] a block splits off its buddies and merges back: the first 8 KiB maps a 1 MiB segment and leaves one
 *       free block of each order 8 KiB .. 512 KiB; put back, the segment is one free block again; the pages it wrote
 *       stay the server's until a trim, and the next request gets them back before any other
 *   B2  [contract] 20,000 random gets and puts of every order keep the pool's invariants (blocks tile every unit, no
 *       two free buddies, lists and counters agree) and no two held blocks overlap; all put back, every unit is one
 *       free block
 *   B3  [contract] segments grow 1, 2, 4 .. 64, 64 MiB; a ROW segment is never unmapped (its pages still go back)
 *   B4  [contract] a GENERAL segment left with nothing held goes back to the system at the trim, but one; an address
 *       in a segment that went back is nobody's (the page map says so); its units are reused by the next segment
 *   B5  [contract] a request above 1 MiB takes a segment of its own of just the pages it needs: the page map covers
 *       it to its last page and not one further; released it waits for a request of its size; the trim unmaps it
 *   B6  [contract] what an address is, told from the page map without reading it: not the backend's (NULL, stack,
 *       malloc, above 48 bits), the first page of a held block, an inner page, a free page, a page given back
 *   B7  [contract] (PR#9229 review, r4924474585 / r4924474575) a late free reads nothing of the address: the pages
 *       are made unreadable (PROT_NONE) before each free -- of a chunk whose block lies in the thread's cache, went
 *       back to the pool, was merged into a larger block that somebody took, is held by another thread's context, or
 *       whose segment went back to the system -- and each is refused and counted without a fault; a late free of a
 *       row value does nothing and counts nothing
 *   B8  [contract] a thread keeps at most memctx_thread_cache_size bytes of released blocks; past it the largest go
 *       to the pool at once, down to half
 *   B9  [contract] a context's blocks: 8 KiB first, each next one twice the last, 1 MiB at most; a request that needs
 *       more takes the order that holds it; a reset starts over from the block it keeps
 *   B10 [contract] a request that needs more than 1 MiB with its headers (bypass raised) takes a dedicated segment
 *       through the context and gives it back at its free
 *   B11 [contract] four threads take and give blocks and run contexts while a fifth frees stale addresses and the
 *       main thread trims: no fault, every stale free refused, the invariants hold
 *   B12 [contract] the two server counters follow every byte: with every thread done, nothing is in contexts and what
 *       is kept outside them is exactly the pool's resident free memory
 *   B13 [contract] the thread's shortcut to the block it freed into last: set by a free that went the long way, used
 *       by the next free of a chunk of that block, forgotten the moment the thread lets the block go (a reset, a
 *       delete, a large chunk's free) -- a late free of an address in it is then refused by the tables like any other;
 *       the shortcut to a ROW segment needs no forgetting
 *
 * Real code: memory_context.c (unit under test) -- mmap/munmap/madvise are the system's.  Faked:
 * memctx_get_thread_state () (a thread_local state), memctx_check_failed () (counts), memctx_debug_log_bypass () and
 * memctx_log_refusal () (no log).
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
#include <vector>

#include <sys/mman.h>

/* ---- fakes ---- */
static thread_local MEMCTX_THREAD tl_state;

MEMCTX_THREAD *
memctx_get_thread_state (cubthread::entry *)
{
  return &tl_state;
}

static std::atomic<int> g_check_failed { 0 };

void
memctx_check_failed (const char *, const void *)
{
  g_check_failed++;
}

void
memctx_debug_log_bypass (INT64, size_t)
{
}

void
memctx_log_refusal (INT64, uint32_t, int)
{
}

/* ---- hooks (hooks.cpp, appended to the TU) ---- */
int memctx_hook_list_count (int kind, int list, int order);
void memctx_hook_set_cache_cap (size_t cap);
INT64 memctx_hook_server_in_use_raw (void);
INT64 memctx_hook_server_cached_raw (void);
int memctx_hook_retired_units (void);
char *memctx_hook_head_addr (const MEMCTX_HEAD * head);
const char *memctx_hook_pool_check (void);

static const size_t KIB = 1024, MIB = 1024 * 1024;
static const size_t CACHE_CAP = 256 * KIB;
enum { LIST_KEPT = 0, LIST_MIXED = 1, LIST_GONE = 2 };

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, CACHE_CAP, MIB, true };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
}

static MEMCTX_POOL_STATS
stats ()
{
  MEMCTX_POOL_STATS s;
  memctx_pool_stats (&s);
  return s;
}

/* everything this thread keeps goes to the pool and everything free back to the system */
static void
drain ()
{
  memctx_thread_release (&tl_state);
  (void) memctx_pool_trim (0);
  memctx_thread_trim_slow (&tl_state);
}

static std::string
check ()
{
  const char *bad = memctx_hook_pool_check ();
  return bad != nullptr ? bad : "";
}

static int
count_order (int kind, int order)
{
  return memctx_hook_list_count (kind, LIST_KEPT, order) + memctx_hook_list_count (kind, LIST_MIXED, order)
    + memctx_hook_list_count (kind, LIST_GONE, order);
}

static int
state_of (const void *p)
{
  const int page = memctx_ptr_page (p);
  return (page == MEMCTX_PAGE_OUTSIDE) ? page : (page & MEMCTX_PAGE_STATE_MASK);
}

static int
order_of (const void *p)
{
  return memctx_ptr_page (p) & MEMCTX_PAGE_ORDER_MASK;
}

TEST_CASE ("B1 a block splits off its buddies and merges back", "[contract]")
{
  backend ();
  const MEMCTX_POOL_STATS s0 = stats ();
  REQUIRE (s0.segments == 0);
  REQUIRE (s0.mapped_bytes == 0);

  size_t resident = 1;
  MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, 1, &resident);
  REQUIRE (h != nullptr);
  char *p = memctx_hook_head_addr (h);
  CHECK (resident == 0);		/* fresh from the system */
  CHECK (((uintptr_t) p & (MIB - 1)) == 0);	/* the low end of a 1 MiB aligned segment */
  MEMCTX_POOL_STATS s = stats ();
  CHECK (s.segments == 1);
  CHECK (s.mapped_bytes == MIB);
  CHECK (s.free_bytes == MIB - 8 * KIB);
  CHECK (s.maps == 1);
  /* the buddies it split off on the way down: one of each order below the segment's */
  for (int o = 1; o <= 7; o++)
    {
      CHECK (memctx_hook_list_count (MEMCTX_GENERAL, LIST_GONE, o) == 1);
    }
  CHECK (count_order (MEMCTX_GENERAL, 8) == 0);
  CHECK (state_of (p) == MEMCTX_PAGE_HEAD);
  CHECK (order_of (p) == 1);
  CHECK (state_of (p + 4096) == MEMCTX_PAGE_INNER);
  CHECK (state_of (p + 8192) == MEMCTX_PAGE_RETURNED);
  CHECK (order_of (p + 8192) == 1);	/* its buddy: a free block of the same order */
  CHECK (check () == "");
  memset (p, 0x5a, 8 * KIB);

  memctx_pool_put (&h, 1);
  s = stats ();
  CHECK (s.free_bytes == MIB);
  CHECK (s.resident_bytes == 8 * KIB);	/* what it wrote is still the server's */
  for (int o = 1; o <= 7; o++)
    {
      CHECK (count_order (MEMCTX_GENERAL, o) == 0);
    }
  /* one block again, some of whose pages are the server's and some the system's */
  CHECK (memctx_hook_list_count (MEMCTX_GENERAL, LIST_MIXED, 8) == 1);
  CHECK (state_of (p) == MEMCTX_PAGE_MIXED_KEPT);
  CHECK (order_of (p) == 8);
  CHECK (state_of (p + 4096) == MEMCTX_PAGE_FREE);
  CHECK (state_of (p + 8192) == MEMCTX_PAGE_RETURNED);
  CHECK (order_of (p + 8192) == 0);
  CHECK (check () == "");

  /* the pages still the server's come back first, and are counted out of the pool's */
  MEMCTX_HEAD *h2 = memctx_pool_get (MEMCTX_GENERAL, 1, &resident);
  REQUIRE (h2 == h);
  CHECK (resident == 8 * KIB);
  CHECK (stats ().resident_bytes == 0);
  CHECK (p[100] == 0x5a);
  /* a second one has to fault its pages in */
  MEMCTX_HEAD *h3 = memctx_pool_get (MEMCTX_GENERAL, 1, &resident);
  REQUIRE (h3 != nullptr);
  CHECK (memctx_hook_head_addr (h3) == p + 8 * KIB);
  CHECK (resident == 0);
  MEMCTX_HEAD *both[2] = { h3, h2 };
  memctx_pool_put (both, 2);
  CHECK (stats ().resident_bytes == 16 * KIB);
  CHECK (count_order (MEMCTX_GENERAL, 8) == 1);

  /* the trim gives the pages back and keeps the block; the one segment stays mapped */
  CHECK (memctx_pool_trim (0) == 16 * KIB);
  s = stats ();
  CHECK (s.resident_bytes == 0);
  CHECK (s.segments == 1);
  CHECK (s.unmaps == 0);
  CHECK (memctx_hook_list_count (MEMCTX_GENERAL, LIST_GONE, 8) == 1);
  CHECK (state_of (p) == MEMCTX_PAGE_RETURNED);
  CHECK (check () == "");
  /* given back: the system hands zero pages */
  h = memctx_pool_get (MEMCTX_GENERAL, 1, &resident);
  REQUIRE (memctx_hook_head_addr (h) == p);
  CHECK (resident == 0);
  CHECK (p[100] == 0);
  memctx_pool_put (&h, 1);
  (void) memctx_pool_trim (0);
}

TEST_CASE ("B2 random gets and puts keep the pool's invariants", "[contract]")
{
  backend ();
  std::mt19937 rng (28848);
  struct held
  {
    MEMCTX_HEAD *head;
    char *addr;
    int order;
  };
  std::vector<held> blocks;
  size_t held_bytes = 0;

  for (int i = 0; i < 20000; i++)
    {
      const bool get = blocks.empty () || (held_bytes < 48 * MIB && rng () % 100 < 55);

      if (get)
	{
	  /* small orders more often: more splitting and merging */
	  const int order = 1 + (int) ((rng () % 8) * (rng () % 8) / 7);
	  size_t resident;
	  MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, order, &resident);
	  REQUIRE (h != nullptr);
	  char *a = memctx_hook_head_addr (h);
	  REQUIRE (((uintptr_t) a & (MEMCTX_ORDER_BYTES (order) - 1)) == 0);	/* aligned to its size */
	  REQUIRE (state_of (a) == MEMCTX_PAGE_HEAD);
	  REQUIRE (order_of (a) == order);
	  REQUIRE (resident <= MEMCTX_ORDER_BYTES (order));
	  /* its own address at both ends: an overlap with another held block would show at the put */
	  *(char **) a = a;
	  *(char **) (a + MEMCTX_ORDER_BYTES (order) - sizeof (char *)) = a;
	  blocks.push_back ({ h, a, order });
	  held_bytes += MEMCTX_ORDER_BYTES (order);
	}
      else
	{
	  const size_t at = rng () % blocks.size ();
	  held b = blocks[at];
	  blocks[at] = blocks.back ();
	  blocks.pop_back ();
	  REQUIRE (*(char **) b.addr == b.addr);
	  REQUIRE (*(char **) (b.addr + MEMCTX_ORDER_BYTES (b.order) - sizeof (char *)) == b.addr);
	  memctx_pool_put (&b.head, 1);
	  REQUIRE (state_of (b.addr) < MEMCTX_PAGE_HEAD);
	  held_bytes -= MEMCTX_ORDER_BYTES (b.order);
	}
      if (i % 500 == 0)
	{
	  if (i % 2000 == 0)
	    {
	      /* pages go back in between: blocks of every state meet */
	      (void) memctx_pool_trim ((rng () % 4) * MIB);
	    }
	  REQUIRE (check () == "");
	  REQUIRE (stats ().mapped_bytes - stats ().free_bytes == held_bytes);
	}
    }
  /* in batches, as a thread's cache gives them */
  while (!blocks.empty ())
    {
      MEMCTX_HEAD *batch[64];
      int n = 0;
      while (n < 64 && !blocks.empty ())
	{
	  batch[n++] = blocks.back ().head;
	  blocks.pop_back ();
	}
      memctx_pool_put (batch, n);
    }
  CHECK (check () == "");
  const MEMCTX_POOL_STATS s = stats ();
  CHECK (s.free_bytes == s.mapped_bytes);
  /* every unit is one free block again */
  for (int o = 1; o <= 7; o++)
    {
      CHECK (count_order (MEMCTX_GENERAL, o) == 0);
    }
  CHECK ((size_t) count_order (MEMCTX_GENERAL, 8) == s.mapped_bytes / MIB);
  (void) memctx_pool_trim (0);
  CHECK (check () == "");
}

TEST_CASE ("B3 segments grow 1, 2, 4 .. 64, 64 MiB; a ROW segment is never unmapped", "[contract]")
{
  backend ();
  /* ROW: no segment of that kind yet, so the sizes start at 1 MiB whatever the cases before left */
  std::vector<MEMCTX_HEAD *> blocks;
  std::vector<size_t> grown;
  size_t mapped = stats ().mapped_bytes;
  const uint64_t unmaps0 = stats ().unmaps;

  while (grown.size () < 8)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_ROW, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
      const size_t now = stats ().mapped_bytes;
      if (now != mapped)
	{
	  grown.push_back (now - mapped);
	  mapped = now;
	}
    }
  const std::vector<size_t> want = { MIB, 2 * MIB, 4 * MIB, 8 * MIB, 16 * MIB, 32 * MIB, 64 * MIB, 64 * MIB };
  CHECK (grown == want);
  CHECK (blocks.size () == 1 + 2 + 4 + 8 + 16 + 32 + 64 + 1);
  char *first = memctx_hook_head_addr (blocks.front ());
  CHECK ((memctx_ptr_page (first) & MEMCTX_PAGE_ROW) != 0);
  CHECK (memctx_is_row_ptr (first + 12345));
  first[0] = 1;
  CHECK (check () == "");

  memctx_pool_put (blocks.data (), 64);
  memctx_pool_put (blocks.data () + 64, (int) blocks.size () - 64);
  CHECK (check () == "");
  (void) memctx_pool_trim (0);
  const MEMCTX_POOL_STATS s = stats ();
  CHECK (s.mapped_bytes == mapped);	/* all of them still mapped */
  CHECK (s.unmaps == unmaps0);
  CHECK (s.resident_bytes == 0);	/* their pages went back */
  /* a free page of a ROW segment still says ROW: a late free of a row value there does nothing */
  CHECK (memctx_is_row_ptr (first + 12345));
  CHECK (state_of (first) == MEMCTX_PAGE_RETURNED);
  CHECK (check () == "");
}

TEST_CASE ("B4 a GENERAL segment with nothing held goes back to the system, but one", "[contract]")
{
  backend ();
  (void) memctx_pool_trim (0);
  const MEMCTX_POOL_STATS s0 = stats ();
  const int retired0 = memctx_hook_retired_units ();
  std::vector<MEMCTX_HEAD *> blocks;
  std::vector<char *> addrs;

  /* until three more segments are mapped */
  while (stats ().maps < s0.maps + 3)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
      addrs.push_back (memctx_hook_head_addr (h));
      addrs.back ()[0] = 7;
    }
  const MEMCTX_POOL_STATS s1 = stats ();
  CHECK (s1.segments == s0.segments + 3);
  for (char *a:addrs)
    {
      CHECK (memctx_owns_ptr (a + 5000));
    }

  /* one block still held: its segment stays, the others go */
  MEMCTX_HEAD *kept = blocks.back ();
  char *kept_addr = addrs.back ();
  blocks.pop_back ();
  for (size_t i = 0; i < blocks.size (); i += 64)
    {
      memctx_pool_put (blocks.data () + i, (int) std::min<size_t> (64, blocks.size () - i));
    }
  CHECK (stats ().unmaps == s0.unmaps);	/* a put never unmaps */
  (void) memctx_pool_trim (0);
  MEMCTX_POOL_STATS s2 = stats ();
  CHECK (s2.segments >= 1);
  CHECK (s2.unmaps > s0.unmaps);
  CHECK (memctx_owns_ptr (kept_addr));
  CHECK (kept_addr[0] == 7);
  int gone = 0;
  for (char *a:addrs)
    {
      if (!memctx_owns_ptr (a))
	{
	  gone++;
	  CHECK (memctx_unit_of (a) == nullptr);
	  CHECK (memctx_ptr_page (a + 100000) == MEMCTX_PAGE_OUTSIDE);
	}
    }
  CHECK (gone > 0);
  /* the units of the segments that went wait for the next segment: none was given back */
  CHECK (memctx_hook_retired_units () > retired0);
  CHECK (check () == "");

  memctx_pool_put (&kept, 1);
  (void) memctx_pool_trim (0);
  s2 = stats ();
  /* nothing held anywhere: one GENERAL segment is all that stays of the kind */
  CHECK (s2.mapped_bytes == s2.free_bytes);
  const int general_units = count_order (MEMCTX_GENERAL, 8);
  CHECK ((general_units == 1 || general_units == 2 || general_units == 4 || general_units == 8 || general_units == 16
	  || general_units == 32 || general_units == 64));
  CHECK (check () == "");

  /* the next segments take the retired units before any new one */
  const int retired1 = memctx_hook_retired_units ();
  blocks.clear ();
  while (stats ().maps < s2.maps + 1)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
    }
  CHECK (memctx_hook_retired_units () < retired1);
  memctx_pool_put (blocks.data (), (int) blocks.size ());
  (void) memctx_pool_trim (0);
  CHECK (check () == "");
}

TEST_CASE ("B5 a request above 1 MiB takes a segment of its own, of just its pages", "[contract]")
{
  backend ();
  const MEMCTX_POOL_STATS s0 = stats ();
  const size_t size = 3 * MIB + 5000;	/* 770 pages: two whole units and two pages of a third */
  const size_t bytes = 3 * MIB + 8192;
  size_t resident = 1;
  MEMCTX_HEAD *h = memctx_pool_get_dedicated (MEMCTX_GENERAL, size, &resident);
  REQUIRE (h != nullptr);
  char *p = memctx_hook_head_addr (h);
  CHECK (resident == 0);
  CHECK (((uintptr_t) p & (MIB - 1)) == 0);
  MEMCTX_POOL_STATS s = stats ();
  CHECK (s.mapped_bytes == s0.mapped_bytes + bytes);
  CHECK (s.dedicated == s0.dedicated + 1);
  CHECK (s.free_bytes == s0.free_bytes);
  /* held, from its first page to its last, and not one page further */
  CHECK (state_of (p) == MEMCTX_PAGE_HEAD);
  CHECK (order_of (p) == MEMCTX_ORDER_DEDICATED);
  CHECK (state_of (p + 4096) == MEMCTX_PAGE_INNER);
  CHECK (state_of (p + MIB + 77) == MEMCTX_PAGE_INNER);
  CHECK (state_of (p + 2 * MIB + 4096) == MEMCTX_PAGE_INNER);
  CHECK (state_of (p + bytes - 1) == MEMCTX_PAGE_INNER);
  CHECK (memctx_owns_ptr (p + bytes - 1));
  CHECK (!memctx_owns_ptr (p + bytes));
  CHECK (memctx_ptr_page (p + bytes) == MEMCTX_PAGE_OUTSIDE);
  memset (p, 0x33, bytes);		/* all of it is there */
  CHECK (check () == "");

  /* released: nobody's, still mapped; a free of an address in it finds no held block */
  memctx_pool_put_dedicated (h);
  CHECK (state_of (p) == MEMCTX_PAGE_FREE);
  CHECK (memctx_owns_ptr (p + MIB + 77));
  CHECK (stats ().resident_bytes == s0.resident_bytes + bytes);
  CHECK (check () == "");
  const uint64_t before = memctx_foreign_free_count ();
  CHECK (!memctx_free_checked (&tl_state, p + 80));
  CHECK (!memctx_free_checked (&tl_state, p + MIB + 80));
  CHECK (!memctx_free_checked (&tl_state, p + 3 * MIB + 80));
  CHECK (memctx_foreign_free_count () == before + 3);

  /* a request of another size maps its own; one of the same size takes this one back, pages and all */
  MEMCTX_HEAD *other = memctx_pool_get_dedicated (MEMCTX_GENERAL, 2 * MIB, &resident);
  REQUIRE (other != nullptr);
  CHECK (other != h);
  CHECK (resident == 0);
  MEMCTX_HEAD *again = memctx_pool_get_dedicated (MEMCTX_GENERAL, size - 900, &resident);
  CHECK (again == h);
  CHECK (resident == bytes);
  CHECK (p[bytes - 1] == 0x33);
  CHECK (stats ().resident_bytes == s0.resident_bytes);
  memctx_pool_put_dedicated (again);
  memctx_pool_put_dedicated (other);
  char *other_addr = memctx_hook_head_addr (other);

  /* the trim unmaps both */
  const size_t given = memctx_pool_trim (stats ().resident_bytes);
  CHECK (given == bytes + 2 * MIB);
  s = stats ();
  CHECK (s.dedicated == s0.dedicated);
  CHECK (s.mapped_bytes == s0.mapped_bytes);
  CHECK (!memctx_owns_ptr (p));
  CHECK (!memctx_owns_ptr (p + MIB + 77));
  CHECK (!memctx_owns_ptr (p + bytes - 1));
  CHECK (!memctx_owns_ptr (other_addr));
  CHECK (check () == "");
}

TEST_CASE ("B6 what an address is, told from the page map without reading it", "[contract]")
{
  backend ();
  int on_stack = 0;
  void *heap = malloc (100);

  CHECK (memctx_ptr_page (nullptr) == MEMCTX_PAGE_OUTSIDE);
  CHECK (memctx_ptr_page (&on_stack) == MEMCTX_PAGE_OUTSIDE);
  CHECK (memctx_ptr_page (heap) == MEMCTX_PAGE_OUTSIDE);
  CHECK (!memctx_owns_ptr (heap));
  CHECK (!memctx_is_row_ptr (heap));
  /* beyond what the map covers: not an index into it */
  CHECK (memctx_ptr_page ((void *) ((uintptr_t) 1 << 48)) == MEMCTX_PAGE_OUTSIDE);
  CHECK (memctx_ptr_page ((void *) UINTPTR_MAX) == MEMCTX_PAGE_OUTSIDE);
  CHECK (memctx_unit_of ((void *) ((uintptr_t) 0xffff800000000000ULL)) == nullptr);
  free (heap);

  size_t resident;
  MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, 4, &resident);	/* 64 KiB */
  REQUIRE (h != nullptr);
  char *p = memctx_hook_head_addr (h);
  MEMCTX_UNIT *unit = memctx_unit_of (p);
  REQUIRE (unit != nullptr);
  CHECK (unit->base == ((uintptr_t) p & ~(uintptr_t) (MIB - 1)));
  CHECK (memctx_unit_of (p + 60000) == unit);
  /* any address of the block leads to its head */
  for (size_t off = 0; off < 64 * KIB; off += 4096)
    {
      const int page = memctx_unit_page (unit, p + off + 17);
      REQUIRE (MEMCTX_PAGE_IS_HELD (page));
      REQUIRE (MEMCTX_PAGE_IS_HELD_GENERAL (page));
      REQUIRE ((page & MEMCTX_PAGE_STATE_MASK) == (off == 0 ? MEMCTX_PAGE_HEAD : MEMCTX_PAGE_INNER));
      REQUIRE (memctx_unit_head (unit, p + off + 17, page) == h);
    }
  CHECK (h->owner == nullptr);	/* held by nobody's context */
  memset (p, 1, 64 * KIB);
  memctx_pool_put (&h, 1);
  CHECK (state_of (p + 8192) == MEMCTX_PAGE_FREE);
  CHECK (!MEMCTX_PAGE_IS_HELD (memctx_ptr_page (p)));
  CHECK (memctx_owns_ptr (p));
  (void) memctx_pool_trim (0);
  CHECK (state_of (p + 8192) == MEMCTX_PAGE_RETURNED);
  CHECK (memctx_owns_ptr (p));
}

/* a free of a stale address must be settled by the tables alone: its pages are unreadable while it runs */
static bool
free_unreadable (char *page_start, size_t bytes, void *stale)
{
  REQUIRE (mprotect (page_start, bytes, PROT_NONE) == 0);
  const bool freed = memctx_free_checked (&tl_state, stale);
  const bool live = memctx_ptr_is_live (&tl_state, stale);
  REQUIRE (mprotect (page_start, bytes, PROT_READ | PROT_WRITE) == 0);
  return freed || live;
}

static bool
row_free_unreadable (char *page_start, size_t bytes, void *stale)
{
  REQUIRE (mprotect (page_start, bytes, PROT_NONE) == 0);
  const bool freed = memctx_free_checked (&tl_state, stale);
  REQUIRE (mprotect (page_start, bytes, PROT_READ | PROT_WRITE) == 0);
  return freed;
}

TEST_CASE ("B7 a late free reads nothing of the address", "[contract]")
{
  backend ();
  drain ();
  memctx_hook_set_cache_cap (CACHE_CAP);

  /* 1. the block waits in the thread's cache */
  MEMCTX *ctx = memctx_create (nullptr, "late", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  char *p = (char *) memctx_alloc (ctx, 100);
  REQUIRE (p != nullptr);
  char *blk = (char *) ((uintptr_t) p & ~(uintptr_t) (8 * KIB - 1));
  CHECK (state_of (p) == MEMCTX_PAGE_HEAD);
  CHECK (order_of (p) == 1);		/* a context starts with 8 KiB */
  CHECK (memctx_ptr_is_live (&tl_state, p));
  CHECK (memctx_ptr_context (&tl_state, p) == ctx);
  memctx_delete (ctx);
  CHECK (tl_state.cached_bytes == 8 * KIB);
  CHECK (state_of (p) == MEMCTX_PAGE_HEAD);	/* the thread still holds it */
  uint64_t n = memctx_foreign_free_count ();
  CHECK (!free_unreadable (blk, 8 * KIB, p));
  CHECK (memctx_foreign_free_count () == n + 1);

  /* 2. the block went back to the pool (and merged with its buddies on the way) */
  memctx_hook_set_cache_cap (0);
  memctx_thread_release (&tl_state);
  CHECK (tl_state.cached_bytes == 0);
  CHECK (state_of (p) < MEMCTX_PAGE_HEAD);
  n = memctx_foreign_free_count ();
  CHECK (!free_unreadable (blk, 8 * KIB, p));
  CHECK (memctx_foreign_free_count () == n + 1);

  /* 3. merged into a larger block that somebody took: the address is inside it, its head names nobody */
  char *unit_base = (char *) ((uintptr_t) p & ~(uintptr_t) (MIB - 1));
  std::vector<MEMCTX_HEAD *> taken;
  MEMCTX_HEAD *cover = nullptr;
  for (int i = 0; i < 400 && cover == nullptr; i++)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      taken.push_back (h);
      if (memctx_hook_head_addr (h) == unit_base)
	{
	  cover = h;
	}
    }
  REQUIRE (cover != nullptr);
  CHECK (state_of (p) == ((p - unit_base < 4096) ? MEMCTX_PAGE_HEAD : MEMCTX_PAGE_INNER));
  CHECK (order_of (p) == MEMCTX_MAX_ORDER);
  memset (unit_base, 0xff, MIB);	/* a value's bytes where the old block's header and chunk were */
  n = memctx_foreign_free_count ();
  CHECK (!free_unreadable (unit_base, MIB, p));
  CHECK (memctx_foreign_free_count () == n + 1);
  for (size_t i = 0; i < taken.size (); i += 64)
    {
      memctx_pool_put (taken.data () + i, (int) std::min<size_t> (64, taken.size () - i));
    }

  /* 4. a context of another thread holds the block */
  std::atomic<int> step { 0 };
  char *q = nullptr;
  std::thread other ([&] {
    MEMCTX *theirs = memctx_create (nullptr, "theirs", MEMCTX_GENERAL, nullptr);
    q = (char *) memctx_alloc (theirs, 200);
    step = 1;
    while (step != 2)
      {
	std::this_thread::yield ();
      }
    /* its chunk is intact: the other thread's free did nothing */
    void *same = nullptr;
    memctx_free (q);
    same = memctx_alloc (theirs, 200);
    if (same != q)
      {
	g_check_failed += 1000;
      }
    memctx_delete (theirs);
    memctx_thread_release (&tl_state);
  });
  while (step != 1)
    {
      std::this_thread::yield ();
    }
  REQUIRE (q != nullptr);
  n = memctx_foreign_free_count ();
  const int failed0 = g_check_failed;
  CHECK (!free_unreadable ((char *) ((uintptr_t) q & ~(uintptr_t) (8 * KIB - 1)), 8 * KIB, q));
  CHECK (memctx_foreign_free_count () == n + 1);
  step = 2;
  other.join ();
  CHECK (g_check_failed - failed0 < 1000);

  /* 5. the segment went back to the system: nothing is mapped at the address at all */
  taken.clear ();
  std::vector<char *> addrs;
  const uint64_t maps0 = stats ().maps;
  while (stats ().maps < maps0 + 2)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      taken.push_back (h);
      addrs.push_back (memctx_hook_head_addr (h));
    }
  CHECK (!memctx_ptr_is_live (&tl_state, addrs.back () + 4096));
  for (size_t i = 0; i < taken.size (); i += 64)
    {
      memctx_pool_put (taken.data () + i, (int) std::min<size_t> (64, taken.size () - i));
    }
  (void) memctx_pool_trim (0);
  char *dead = nullptr;
  for (char *a:addrs)
    {
      if (!memctx_owns_ptr (a))
	{
	  dead = a;
	}
    }
  REQUIRE (dead != nullptr);
  n = memctx_foreign_free_count ();
  CHECK (!memctx_free_checked (&tl_state, dead + 4096 + 80));
  CHECK (!memctx_ptr_is_live (&tl_state, dead + 4096 + 80));
  CHECK (!memctx_free_checked (&tl_state, addrs.back () + 4096 + 80));
  CHECK (memctx_foreign_free_count () == n + 2);

  /* 6. a row value: its free does nothing and counts nothing, whatever became of its block */
  memctx_hook_set_cache_cap (CACHE_CAP);
  MEMCTX *row = memctx_create (nullptr, "row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  char *v = (char *) memctx_alloc (row, 64);
  REQUIRE (v != nullptr);
  char *vblk = (char *) ((uintptr_t) v & ~(uintptr_t) (8 * KIB - 1));
  CHECK (memctx_is_row_ptr (v));
  n = memctx_foreign_free_count ();
  CHECK (!memctx_free_checked (&tl_state, v));	/* live: still nothing to do */
  memctx_reset (row);
  CHECK (!row_free_unreadable (vblk, 8 * KIB, v));
  memctx_delete (row);
  CHECK (!row_free_unreadable (vblk, 8 * KIB, v));	/* in the thread's cache */
  CHECK (!memctx_ptr_is_live (&tl_state, v));
  memctx_hook_set_cache_cap (0);
  memctx_thread_release (&tl_state);
  CHECK (!row_free_unreadable (vblk, 8 * KIB, v));	/* in the pool */
  (void) memctx_pool_trim (0);
  CHECK (!row_free_unreadable (vblk, 8 * KIB, v));	/* its pages with the system */
  CHECK (memctx_is_row_ptr (v));
  CHECK (memctx_foreign_free_count () == n);
  memctx_hook_set_cache_cap (CACHE_CAP);
  CHECK (check () == "");
}

TEST_CASE ("B8 a thread keeps at most its cap of released blocks", "[contract]")
{
  backend ();
  drain ();
  memctx_hook_set_cache_cap (CACHE_CAP);
  const MEMCTX_POOL_STATS s0 = stats ();

  /* 40 contexts of 8 KiB: 320 KiB released one after another */
  std::vector<MEMCTX *> ctxs;
  for (int i = 0; i < 40; i++)
    {
      MEMCTX *c = memctx_create (nullptr, "small", MEMCTX_GENERAL, nullptr);
      REQUIRE (c != nullptr);
      ctxs.push_back (c);
    }
  CHECK (tl_state.mem_allocated == 40 * 8 * KIB);
  CHECK (stats ().mapped_bytes - stats ().free_bytes == 40 * 8 * KIB);
  size_t most = 0;
  for (MEMCTX * c:ctxs)
    {
      memctx_delete (c);
      most = std::max (most, tl_state.cached_bytes);
      REQUIRE (tl_state.cached_bytes <= CACHE_CAP);
    }
  CHECK (most == CACHE_CAP);
  /* the 33rd passed the cap: down to half, then 7 more */
  CHECK (tl_state.cached_bytes == CACHE_CAP / 2 + 7 * 8 * KIB);
  CHECK (tl_state.pool_dirty);
  /* what left the thread is free in the pool, its pages still the server's -- no system call on the way */
  MEMCTX_POOL_STATS s = stats ();
  CHECK (s.mapped_bytes - s.free_bytes == tl_state.cached_bytes);
  CHECK (s.resident_bytes == s0.resident_bytes + 40 * 8 * KIB - tl_state.cached_bytes);

  /* the next context takes a kept block: nothing leaves the pool */
  MEMCTX *c = memctx_create (nullptr, "again", MEMCTX_GENERAL, nullptr);
  REQUIRE (c != nullptr);
  CHECK (stats ().free_bytes == s.free_bytes);
  memctx_delete (c);

  /* a block larger than the whole cap is not kept at all, and takes the others down to half with it */
  c = memctx_create (nullptr, "big", MEMCTX_GENERAL, nullptr);
  void *big = memctx_alloc (c, 600 * KIB);
  REQUIRE (big != nullptr);
  CHECK (order_of (big) == MEMCTX_MAX_ORDER);
  memctx_delete (c);
  CHECK (tl_state.cached_bytes <= CACHE_CAP);
  CHECK (check () == "");
  drain ();
  CHECK (tl_state.cached_bytes == 0);
}

TEST_CASE ("B9 a context's blocks: 8 KiB first, each next one twice the last, 1 MiB at most", "[contract]")
{
  backend ();
  drain ();
  MEMCTX root;
  REQUIRE (memctx_init (&root, nullptr, "grow", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  CHECK (memctx_mem_allocated (&root, false) == 0);

  std::vector<size_t> steps;
  size_t held = 0;
  while (steps.size () < 10)
    {
      REQUIRE (memctx_alloc (&root, 1000) != nullptr);
      const size_t now = memctx_mem_allocated (&root, false);
      if (now != held)
	{
	  steps.push_back (now - held);
	  held = now;
	}
    }
  const std::vector<size_t> want = { 8 * KIB, 16 * KIB, 32 * KIB, 64 * KIB, 128 * KIB, 256 * KIB, 512 * KIB, MIB, MIB,
    MIB
  };
  CHECK (steps == want);

  /* a reset keeps the first block and starts over from it */
  memctx_reset (&root);
  CHECK (memctx_mem_allocated (&root, false) == 8 * KIB);
  held = 8 * KIB;
  steps.clear ();
  while (steps.size () < 2)
    {
      REQUIRE (memctx_alloc (&root, 1000) != nullptr);
      const size_t now = memctx_mem_allocated (&root, false);
      if (now != held)
	{
	  steps.push_back (now - held);
	  held = now;
	}
    }
  CHECK (steps == std::vector<size_t> ({ 16 * KIB, 32 * KIB }));
  memctx_delete (&root);

  /* a chunk that does not fit the next block's size takes the order that holds it */
  REQUIRE (memctx_init (&root, nullptr, "grow2", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  void *page = memctx_alloc (&root, 16 * KIB);	/* the last size class: 16,400 bytes with its header */
  REQUIRE (page != nullptr);
  CHECK (memctx_mem_allocated (&root, false) == 32 * KIB);
  CHECK (order_of (page) == 3);
  /* above the classes: a block of its own, of the order that holds it */
  void *large = memctx_alloc (&root, 100 * KIB);
  REQUIRE (large != nullptr);
  CHECK (order_of (large) == 5);
  CHECK (memctx_mem_allocated (&root, false) == 32 * KIB + 128 * KIB);
  CHECK (memctx_usable_size (large) >= 100 * KIB);
  memctx_free (large);
  CHECK (memctx_mem_allocated (&root, false) == 32 * KIB);
  memctx_delete (&root);

  /* a ROW context grows the same way */
  REQUIRE (memctx_init (&root, nullptr, "rows", MEMCTX_ROW, nullptr) == NO_ERROR);
  held = 0;
  steps.clear ();
  while (steps.size () < 4)
    {
      REQUIRE (memctx_alloc (&root, 4000) != nullptr);
      const size_t now = memctx_mem_allocated (&root, false);
      if (now != held)
	{
	  steps.push_back (now - held);
	  held = now;
	}
    }
  CHECK (steps == std::vector<size_t> ({ 8 * KIB, 16 * KIB, 32 * KIB, 64 * KIB }));
  memctx_delete (&root);
  CHECK (tl_state.live_contexts == 0);
  drain ();
}

TEST_CASE ("B10 a request that needs more than 1 MiB takes a dedicated segment through its context", "[contract]")
{
  backend ();
  drain ();
  const size_t bypass0 = memctx_Bypass_size;
  const MEMCTX_POOL_STATS s0 = stats ();
  MEMCTX *ctx = memctx_create (nullptr, "wide", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);

  /* the bypass size itself (1 MiB) is a context's, and with its headers it is past the largest block */
  char *p = (char *) memctx_alloc (ctx, MIB);
  REQUIRE (p != nullptr);
  CHECK (order_of (p) == MEMCTX_ORDER_DEDICATED);
  CHECK (stats ().dedicated == s0.dedicated + 1);
  CHECK (memctx_mem_allocated (ctx, false) == 8 * KIB + MIB + 4096);	/* just the pages it needs */
  CHECK (memctx_usable_size (p) >= MIB);
  memset (p, 0x11, MIB);
  CHECK (memctx_ptr_is_live (&tl_state, p));
  CHECK (memctx_alloc (ctx, MIB + 1) == nullptr);	/* above the bypass size: the private heap's */

  memctx_Bypass_size = 8 * MIB;
  char *q = (char *) memctx_alloc (ctx, 5 * MIB);
  REQUIRE (q != nullptr);
  CHECK (stats ().dedicated == s0.dedicated + 2);
  q[5 * MIB - 1] = 1;
  /* it grows in place while its pages hold it, and moves when they do not */
  CHECK (memctx_realloc (ctx, q, 5 * MIB + 100) == q);
  char *moved = (char *) memctx_realloc (ctx, p, 2 * MIB);
  REQUIRE (moved != nullptr);
  CHECK (moved != p);
  CHECK (moved[MIB - 1] == 0x11);
  CHECK (stats ().dedicated == s0.dedicated + 3);	/* the old one waits in the pool, still mapped */
  CHECK (!memctx_ptr_is_live (&tl_state, p));

  /* freed: the segment is the pool's at once, never the thread's cache */
  const size_t cached = tl_state.cached_bytes;
  memctx_free (q);
  CHECK (tl_state.cached_bytes == cached);
  CHECK (tl_state.pool_dirty);
  CHECK (!memctx_ptr_is_live (&tl_state, q));
  memctx_delete (ctx);
  memctx_Bypass_size = bypass0;
  CHECK (check () == "");
  drain ();
  CHECK (stats ().dedicated == s0.dedicated);
  CHECK (!memctx_owns_ptr (q));
}

TEST_CASE ("B11 threads take and give blocks while stale addresses are freed and the pool is trimmed", "[contract]")
{
  backend ();
  drain ();
  memctx_hook_set_cache_cap (64 * KIB);
  const int failed0 = g_check_failed;
  std::atomic<bool> stop { false };
  std::atomic<uint64_t> stale_frees { 0 }, stale_freed { 0 };
  std::atomic<char *> recent[64];
  for (auto & r:recent)
    {
      r = nullptr;
    }

  auto worker = [&] (unsigned seed) {
    std::mt19937 rng (seed);
    std::vector<MEMCTX_HEAD *> held;
    for (int i = 0; i < 6000; i++)
      {
	const unsigned what = rng () % 10;
	if (what < 4)
	  {
	    size_t resident;
	    const int order = 1 + (int) (rng () % 8);
	    MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, order, &resident);
	    if (h != nullptr)
	      {
		char *a = memctx_hook_head_addr (h);
		a[0] = (char) order;
		a[MEMCTX_ORDER_BYTES (order) - 1] = (char) order;
		held.push_back (h);
	      }
	  }
	else if (what < 7 && !held.empty ())
	  {
	    const size_t at = rng () % held.size ();
	    MEMCTX_HEAD *h = held[at];
	    held[at] = held.back ();
	    held.pop_back ();
	    memctx_pool_put (&h, 1);
	  }
	else
	  {
	    /* a context: chunks of every class, some freed, then gone with its blocks */
	    MEMCTX *c = memctx_create (nullptr, "worker", (rng () % 4 == 0) ? MEMCTX_ROW : MEMCTX_GENERAL, nullptr);
	    if (c == nullptr)
	      {
		continue;
	      }
	    std::vector<void *> chunks;
	    const int n = 1 + (int) (rng () % 60);
	    for (int j = 0; j < n; j++)
	      {
		void *p = memctx_alloc (c, 1 + rng () % 30000);
		if (p != nullptr)
		  {
		    memset (p, 0x77, 8);
		    chunks.push_back (p);
		    recent[rng () % 64] = (char *) p;
		  }
	      }
	    for (size_t j = 0; j < chunks.size (); j += 2)
	      {
		memctx_free (chunks[j]);
	      }
	    memctx_delete (c);
	    if (rng () % 16 == 0)
	      {
		memctx_thread_trim (&tl_state);
	      }
	  }
      }
    while (!held.empty ())
      {
	MEMCTX_HEAD *h = held.back ();
	held.pop_back ();
	memctx_pool_put (&h, 1);
      }
    memctx_thread_release (&tl_state);
  };

  /* frees addresses other threads' contexts handed out a moment ago: never this thread's to free */
  std::thread stale ([&] {
    std::mt19937 rng (99);
    while (!stop)
      {
	char *p = recent[rng () % 64].load ();
	if (p != nullptr)
	  {
	    stale_frees++;
	    if (memctx_free_checked (&tl_state, p) || memctx_ptr_is_live (&tl_state, p))
	      {
		stale_freed++;
	      }
	  }
      }
    memctx_thread_release (&tl_state);
  });

  std::vector<std::thread> threads;
  for (unsigned t = 0; t < 4; t++)
    {
      threads.emplace_back (worker, 1000 + t);
    }
  std::thread trimmer ([&] {
    while (!stop)
      {
	(void) memctx_pool_trim (0);
	std::this_thread::yield ();
      }
  });
  for (auto & t:threads)
    {
      t.join ();
    }
  stop = true;
  stale.join ();
  trimmer.join ();

  CHECK (stale_frees > 0);
  CHECK (stale_freed == 0);
#if defined (NDEBUG)
  CHECK (g_check_failed == failed0);
#else
  (void) failed0;
#endif
  CHECK (check () == "");
  const MEMCTX_POOL_STATS s = stats ();
  CHECK (s.free_bytes == s.mapped_bytes);	/* buddy segments: nothing held */
  memctx_hook_set_cache_cap (CACHE_CAP);
}

TEST_CASE ("B12 the two server counters follow every byte", "[contract]")
{
  backend ();
  memctx_hook_set_cache_cap (CACHE_CAP);
  memctx_thread_release (&tl_state);

  /* nothing in contexts anywhere */
  CHECK (memctx_server_mem_allocated () == 0);
  CHECK (memctx_hook_server_in_use_raw () == 0);
  /* what the server counts as kept outside contexts is the threads' caches and the pool's free memory whose pages
   * are still the server's.  The cases above took and gave blocks and trimmed behind the counters' back (the pool's
   * functions leave the counting to their callers), so the two differ by a constant from here on: every step below
   * must keep it */
  auto skew = [] {
    return (int64_t) memctx_server_mem_cached () - (int64_t) (stats ().resident_bytes + tl_state.cached_bytes);
  };
  const int64_t skew0 = skew ();

  MEMCTX *ctx = memctx_create (nullptr, "count", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  for (int i = 0; i < 3000; i++)
    {
      REQUIRE (memctx_alloc (ctx, 2000) != nullptr);
    }
  MEMCTX *row = memctx_create (ctx, "count_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  for (int i = 0; i < 300; i++)
    {
      REQUIRE (memctx_alloc (row, 20000) != nullptr);
    }
  const size_t held = memctx_mem_allocated (ctx, true);
  CHECK (held >= 3000 * 2000 + 300 * 20000);
  CHECK (memctx_server_mem_allocated () == held);
  CHECK (tl_state.mem_allocated == held);
  CHECK (skew () == skew0);
  CHECK (stats ().mapped_bytes - stats ().free_bytes == held + tl_state.cached_bytes);

  memctx_delete (ctx);
  CHECK (memctx_server_mem_allocated () == 0);
  CHECK (tl_state.mem_allocated == 0);
  /* released: in the thread's cache up to its cap, the rest free in the pool -- all still the server's */
  CHECK (skew () == skew0);
  CHECK (stats ().resident_bytes + tl_state.cached_bytes >= held);
  CHECK (tl_state.pool_dirty);

  /* the trim gives back what the pool has past its allowance (16 MiB) and takes it out of the count */
  const size_t resident = stats ().resident_bytes;
  memctx_thread_trim (&tl_state);
  CHECK (!tl_state.pool_dirty);
  CHECK (stats ().resident_bytes == std::min (resident, (size_t) 16 * MIB));
  CHECK (skew () == skew0);

  /* blocks of every state taken again and released */
  ctx = memctx_create (nullptr, "count2", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  for (int i = 0; i < 20000; i++)
    {
      REQUIRE (memctx_alloc (ctx, 3000) != nullptr);
    }
  CHECK (skew () == skew0);
  CHECK (memctx_server_mem_allocated () == memctx_mem_allocated (ctx, true));
  memctx_delete (ctx);
  memctx_thread_release (&tl_state);
  CHECK (skew () == skew0);
  CHECK (memctx_server_mem_allocated () == 0);
  CHECK (stats ().resident_bytes <= 16 * MIB);
  CHECK (check () == "");
}

TEST_CASE ("B13 the thread's shortcut to the block it freed into last", "[contract]")
{
  backend ();
  memctx_hook_set_cache_cap (CACHE_CAP);
  memctx_thread_release (&tl_state);
  REQUIRE (tl_state.free_size == 0);
  REQUIRE (tl_state.row_base == 0);

  MEMCTX *ctx = memctx_create (nullptr, "short", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  char *a = (char *) memctx_alloc (ctx, 100);
  char *b = (char *) memctx_alloc (ctx, 100);
  char *big = (char *) memctx_alloc (ctx, 50000);	/* a block of its own */
  REQUIRE ((a && b && big));
  char *blk = (char *) ((uintptr_t) a & ~(uintptr_t) (8 * KIB - 1));

  /* the first free goes the long way and leaves the block's chunks with the thread */
  CHECK (memctx_free_checked (&tl_state, a));
  CHECK (tl_state.free_base == (uintptr_t) blk + MEMCTX_GENERAL_DATA_OFFSET + MEMCTX_CHUNK_HEADER_SIZE);
  CHECK (tl_state.free_base + tl_state.free_size == (uintptr_t) blk + 8 * KIB);
  CHECK (tl_state.free_ctx == ctx);
  /* the next one of the same block: pushed on the same list either way */
  CHECK (memctx_free_checked (&tl_state, b));
  CHECK (ctx->freelist[memctx_size_class (100)] == (void *) b);
  CHECK (memctx_alloc (ctx, 100) == b);
  CHECK (memctx_alloc (ctx, 100) == a);
  /* a large chunk's block is never the shortcut: its free gives the block back */
  CHECK (memctx_free_checked (&tl_state, big));
  CHECK (tl_state.free_ctx == ctx);
  CHECK (tl_state.free_size != 0);

  /* a chunk of an older epoch in the remembered block is still refused (the reset keeps the block) */
  CHECK (memctx_free_checked (&tl_state, a));
  memctx_reset (ctx);
  uint64_t n = memctx_foreign_free_count ();
  CHECK (tl_state.free_size != 0);
  CHECK_FALSE (memctx_free_checked (&tl_state, b));
  CHECK (memctx_foreign_free_count () == n + 1);

  /* the block let go: the thread forgets it at once, and a late free is settled by the tables, nothing read */
  memctx_delete (ctx);
  CHECK (tl_state.free_size == 0);
  n = memctx_foreign_free_count ();
  CHECK (!free_unreadable (blk, 8 * KIB, b));
  CHECK (memctx_foreign_free_count () == n + 1);

  /* a second block of a context: the shortcut follows the frees, and goes when that block goes at a reset */
  ctx = memctx_create (nullptr, "short2", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);
  std::vector<char *> v;
  for (int i = 0; i < 40; i++)
    {
      v.push_back ((char *) memctx_alloc (ctx, 1000));	/* 8 KiB, 16 KiB, 32 KiB */
      REQUIRE (v.back () != nullptr);
    }
  CHECK (memctx_free_checked (&tl_state, v[39]));
  const uintptr_t second = tl_state.free_base;
  CHECK (second != 0);
  CHECK (memctx_free_checked (&tl_state, v[0]));
  CHECK (tl_state.free_base != second);		/* another block now */
  CHECK (memctx_free_checked (&tl_state, v[38]));
  CHECK (tl_state.free_base == second);
  memctx_reset (ctx);		/* every block but the first goes */
  CHECK (tl_state.free_size == 0);
  memctx_delete (ctx);

  /* a ROW segment: remembered by its 1 MiB, and that needs no forgetting -- the segment stays one */
  MEMCTX *row = memctx_create (nullptr, "short_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  char *v0 = (char *) memctx_alloc (row, 64);
  REQUIRE (v0 != nullptr);
  CHECK_FALSE (memctx_free_checked (&tl_state, v0));
  CHECK (tl_state.row_base == ((uintptr_t) v0 & ~(uintptr_t) (MIB - 1)));
  memctx_delete (row);
  CHECK (tl_state.row_base != 0);
  n = memctx_foreign_free_count ();
  CHECK_FALSE (memctx_free_checked (&tl_state, v0));
  CHECK (memctx_foreign_free_count () == n);
  memctx_thread_release (&tl_state);
  CHECK (tl_state.row_base == 0);
  CHECK (check () == "");
}
