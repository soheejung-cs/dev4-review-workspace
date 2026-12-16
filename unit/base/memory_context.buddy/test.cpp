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
 *   B3  [contract] segments grow 1, 2, 4 .. 64, 64 MiB; an ARENA segment left with nothing held is retired like a
 *       GENERAL one (its addresses still say ARENA, a free of an address there is refused by its page and reads
 *       nothing); growing again maps the retired segments again, size by size, and no fresh address
 *   B4  [contract] a GENERAL segment left with nothing held is retired at the trim, but the smallest: its memory goes
 *       back (nothing can be read there), its addresses stay the backend's -- a late free of one is refused and
 *       counted, never somebody else's to free -- and its units stay; the next segment of its size is the retired
 *       one mapped again, zero pages
 *   B5  [contract] a request above 1 MiB takes a segment of its own of just the pages it needs: the page map covers
 *       it to its last page and not one further; released it waits for a request of its size; the trim retires it,
 *       and a request of just as many pages maps it again
 *   B6  [contract] what an address is, told from the page map without reading it: not the backend's (NULL, stack,
 *       malloc, above 48 bits), the first page of a held block, an inner page, a free page, a page given back
 *   B7  [contract] (PR#9229 review, r4924474585 / r4924474575) a late free reads nothing of the address: the pages
 *       are made unreadable (PROT_NONE) before each free -- of a chunk whose block lies in the thread's cache, went
 *       back to the pool, was merged into a larger block that somebody took, is held by another thread's context, or
 *       whose segment was retired -- and each is refused and counted without a fault; so is a free of an arena's
 *       pointer, by its page alone, whatever became of its block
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
 *       there is no shortcut for an arena's address: each free of one is refused and counted
 *   B14 [contract] the backend keeps the addresses of at most MEMCTX_RETIRED_DEDICATED_MAX retired dedicated segments
 *       of a kind: past that the one retired first goes back to the system for good (its units are reused, a late
 *       free of its address is no longer the backend's to refuse -- the limit the contract states); ARENA ones as
 *       GENERAL ones
 *   B15 [contract] the purge task's period (memctx_pool_purge_period (), called as the daemon calls it): what the pool
 *       kept free and resident for the whole period goes back and no more -- nothing in the period memory came back
 *       in, nothing while the pool's memory comes and goes, the part a period did not need, all of it after a period
 *       nothing was needed in (the emptied segments retire in the same call), a block larger than the period's
 *       least stays; from the segment at the highest address down; a free dedicated segment the same; the server's
 *       count of memory kept outside contexts follows
 *   B17 [defect] a late free of a large chunk whose block the thread took again for small chunks: the address is the
 *       block's first, and what lies before it is another block's memory (or none) -- it is refused without being
 *       read as a chunk header.  (Found in self review of 17916abad: the chunk header was read 8 bytes before the
 *       block; with bytes there that pass for a header of the context's epoch the stale address went onto a free
 *       list.)
 *   B16 [contract] where the purge task runs a thread gives nothing back at the end of its query; where it does not
 *       (SA, before the daemons start) the thread trims the pool to its allowance as before; the task is due at its
 *       interval, never within a second of its last period whoever asks, and never with the interval 0
 *
 * Real code: memory_context.c (unit under test) -- mmap/munmap/madvise are the system's.  Faked:
 * memctx_get_thread_state () (a thread_local state), memctx_check_failed () (counts), memctx_debug_log_bypass () and
 * memctx_log_refusal () (no log).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "error_code.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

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
int memctx_hook_spare_units (void);
int memctx_hook_retired_count (int kind, bool dedicated_only);
int memctx_hook_retired_dedicated_max (void);
void memctx_hook_set_purge_task (int on);
void memctx_hook_server_cached_add (INT64 bytes);
const void *memctx_hook_segment_of (const void *ptr);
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

/* whether a byte can be read at an address, asked of the system (a write from it into a pipe): no fault either way */
static bool
readable (const void *p)
{
  static int fds[2] = { -1, -1 };
  char sink;

  if (fds[0] < 0)
    {
      REQUIRE (pipe (fds) == 0);
    }
  if (write (fds[1], p, 1) != 1)
    {
      return false;
    }
  REQUIRE (read (fds[0], &sink, 1) == 1);
  return true;
}

/* whether an address lies in an ARENA segment: its page says so, nothing of the address is read */
static bool
is_arena_ptr (const void *p)
{
  const int page = memctx_ptr_page (p);
  return page != MEMCTX_PAGE_OUTSIDE && (page & MEMCTX_PAGE_ARENA) != 0;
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

TEST_CASE ("B3 segments grow 1, 2, 4 .. 64, 64 MiB; an ARENA segment retires and is mapped again like any other", "[contract]")
{
  backend ();
  /* ARENA: no segment of that kind yet, so the sizes start at 1 MiB whatever the cases before left */
  std::vector<MEMCTX_HEAD *> blocks;
  std::vector<char *> addrs;
  std::vector<size_t> grown;
  size_t mapped = stats ().mapped_bytes;
  const MEMCTX_POOL_STATS s0 = stats ();

  while (grown.size () < 8)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_ARENA, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
      addrs.push_back (memctx_hook_head_addr (h));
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
  char *first = addrs.front ();
  CHECK ((memctx_ptr_page (first) & MEMCTX_PAGE_ARENA) != 0);
  CHECK (is_arena_ptr (first + 12345));
  for (char *a:addrs)
    {
      a[0] = 1;
    }
  CHECK (check () == "");

  memctx_pool_put (blocks.data (), 64);
  memctx_pool_put (blocks.data () + 64, (int) blocks.size () - 64);
  CHECK (check () == "");
  (void) memctx_pool_trim (0);
  MEMCTX_POOL_STATS s = stats ();
  /* all but the first (the smallest) are retired: their memory went back, their addresses did not */
  CHECK (s.mapped_bytes == s0.mapped_bytes + MIB);
  CHECK (s.retired_bytes == s0.retired_bytes + mapped - s0.mapped_bytes - MIB);
  CHECK (s.retires == s0.retires + 7);
  CHECK (s.unmaps == s0.unmaps);
  CHECK (s.maps == s0.maps + 8);
  CHECK (s.resident_bytes == 0);
  /* every address still says ARENA, retired or not; a free of an address there is refused and counted by its page,
   * and reads nothing -- nothing is mapped to read */
  const uint64_t n = memctx_foreign_free_count ();
  int dead = 0;
  for (char *a:addrs)
    {
      CHECK (is_arena_ptr (a + 12345));
      if (state_of (a) == MEMCTX_PAGE_DEAD)
	{
	  dead++;
	  CHECK (!readable (a));
	  CHECK (memctx_free_routed (&tl_state, a + 4096 + 16) == 0);
	}
      else
	{
	  CHECK (a == first);
	  CHECK (state_of (a) == MEMCTX_PAGE_RETURNED);
	  CHECK (readable (a));
	}
    }
  CHECK (dead == (int) addrs.size () - 1);
  CHECK (memctx_foreign_free_count () == n + (uint64_t) dead);
  CHECK (check () == "");

  /* the kind grows again: the retired segments are mapped again, size by size, at their addresses -- zero pages */
  blocks.clear ();
  while (blocks.size () < addrs.size ())
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_ARENA, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
      CHECK (state_of (memctx_hook_head_addr (h)) == MEMCTX_PAGE_HEAD);
      CHECK (memctx_hook_head_addr (h)[0] == 0);
    }
  s = stats ();
  CHECK (s.maps == s0.maps + 8);	/* no fresh address */
  CHECK (s.revivals == s0.revivals + 7);
  CHECK (s.mapped_bytes == mapped);
  CHECK (s.retired_bytes == s0.retired_bytes);
  CHECK (check () == "");
  memctx_pool_put (blocks.data (), 64);
  memctx_pool_put (blocks.data () + 64, (int) blocks.size () - 64);
  (void) memctx_pool_trim (0);
  CHECK (stats ().retired_bytes == s0.retired_bytes + mapped - s0.mapped_bytes - MIB);
  CHECK (check () == "");
}

TEST_CASE ("B4 a GENERAL segment with nothing held is retired, but the smallest: its addresses stay", "[contract]")
{
  backend ();
  (void) memctx_pool_trim (0);
  const MEMCTX_POOL_STATS s0 = stats ();
  const int spare0 = memctx_hook_spare_units ();
  std::vector<MEMCTX_HEAD *> blocks;
  std::vector<char *> addrs;

  /* until three more segments are mapped */
  while (stats ().segments < s0.segments + 3)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
      addrs.push_back (memctx_hook_head_addr (h));
      addrs.back ()[0] = 7;
    }
  const MEMCTX_POOL_STATS s1 = stats ();
  for (char *a:addrs)
    {
      CHECK (memctx_owns_ptr (a + 5000));
    }

  /* one block still held: its segment stays, the others are retired */
  MEMCTX_HEAD *kept = blocks.back ();
  char *kept_addr = addrs.back ();
  blocks.pop_back ();
  for (size_t i = 0; i < blocks.size (); i += 64)
    {
      memctx_pool_put (blocks.data () + i, (int) std::min<size_t> (64, blocks.size () - i));
    }
  CHECK (stats ().retires == s0.retires);	/* a put never retires */
  (void) memctx_pool_trim (0);
  MEMCTX_POOL_STATS s2 = stats ();
  CHECK (s2.segments >= 2);
  CHECK (s2.retires > s0.retires);
  CHECK (s2.unmaps == s0.unmaps);	/* no address went back */
  CHECK (s2.mapped_bytes + s2.retired_bytes == s1.mapped_bytes + s1.retired_bytes);
  CHECK (s2.retired_bytes > s1.retired_bytes);
  CHECK (memctx_owns_ptr (kept_addr));
  CHECK (kept_addr[0] == 7);
  const uint64_t n = memctx_foreign_free_count ();
  int dead = 0;
  for (char *a:addrs)
    {
      if (state_of (a) == MEMCTX_PAGE_DEAD)
	{
	  dead++;
	  /* the backend's still, by the page map -- and nothing to read there */
	  CHECK (memctx_owns_ptr (a));
	  CHECK (memctx_unit_of (a) != nullptr);
	  CHECK (state_of (a + 100000) == MEMCTX_PAGE_DEAD);
	  CHECK (!readable (a));
	  CHECK (!readable (a + 100000));
	  /* a late free: refused and counted by the page alone, not handed on as somebody else's address */
	  CHECK (memctx_free_routed (&tl_state, a + 4096 + 80) == 0);
	  CHECK (!memctx_ptr_is_live (&tl_state, a + 4096 + 80));
	  CHECK (memctx_ptr_context (&tl_state, a + 4096 + 80) == nullptr);
	}
    }
  CHECK (dead > 0);
  CHECK (memctx_foreign_free_count () == n + (uint64_t) dead);
  /* a retired segment keeps its units: none became spare */
  CHECK (memctx_hook_spare_units () == spare0);
  CHECK (check () == "");

  memctx_pool_put (&kept, 1);
  (void) memctx_pool_trim (0);
  s2 = stats ();
  /* nothing held anywhere: the smallest GENERAL segment (1 MiB, the first) is all that stays mapped of the kind */
  CHECK (s2.mapped_bytes == s2.free_bytes);
  CHECK (count_order (MEMCTX_GENERAL, 8) == 1);
  CHECK (state_of (kept_addr) == MEMCTX_PAGE_DEAD);
  CHECK (check () == "");

  /* the next segment is a retired one mapped again: no fresh address, zero pages, the same units */
  blocks.clear ();
  char *revived = nullptr;
  while (stats ().segments < s2.segments + 1)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (MEMCTX_GENERAL, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      blocks.push_back (h);
      revived = memctx_hook_head_addr (h);
    }
  const MEMCTX_POOL_STATS s3 = stats ();
  CHECK (s3.maps == s2.maps);
  CHECK (s3.revivals == s2.revivals + 1);
  CHECK (s3.retired_bytes < s2.retired_bytes);
  CHECK (std::find (addrs.begin (), addrs.end (), revived) != addrs.end ());
  CHECK (state_of (revived) == MEMCTX_PAGE_HEAD);
  CHECK (readable (revived));
  CHECK (revived[0] == 0);		/* the 7 written before it was retired went with its memory */
  CHECK (memctx_hook_spare_units () == spare0);
  /* a late free of an address handed out before the retirement: its block is somebody's again, not the caller's */
  const uint64_t n2 = memctx_foreign_free_count ();
  CHECK (!memctx_free_checked (&tl_state, revived + 4096 + 80));
  CHECK (memctx_foreign_free_count () == n2 + 1);
  CHECK (check () == "");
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

  /* the trim retires both: their memory goes, their addresses stay to the last page and not one further */
  const size_t given = memctx_pool_trim (stats ().resident_bytes);
  CHECK (given == bytes + 2 * MIB);
  s = stats ();
  CHECK (s.dedicated == s0.dedicated);
  CHECK (s.mapped_bytes == s0.mapped_bytes);
  CHECK (s.retired_bytes == s0.retired_bytes + bytes + 2 * MIB);
  CHECK (s.unmaps == s0.unmaps);
  CHECK (state_of (p) == MEMCTX_PAGE_DEAD);
  CHECK (state_of (p + 4096) == MEMCTX_PAGE_DEAD);
  CHECK (memctx_owns_ptr (p + MIB + 77));
  CHECK (state_of (p + bytes - 1) == MEMCTX_PAGE_DEAD);
  CHECK (!memctx_owns_ptr (p + bytes));
  CHECK (state_of (other_addr) == MEMCTX_PAGE_DEAD);
  CHECK (!readable (p));
  CHECK (!readable (p + MIB + 77));
  CHECK (!readable (p + bytes - 1));
  /* a late free anywhere in it: refused and counted, the backend's own to refuse */
  const uint64_t before2 = memctx_foreign_free_count ();
  CHECK (memctx_free_routed (&tl_state, p + 80) == 0);
  CHECK (memctx_free_routed (&tl_state, p + MIB + 80) == 0);
  CHECK (memctx_free_routed (&tl_state, p + 3 * MIB + 80) == 0);
  CHECK (memctx_foreign_free_count () == before2 + 3);
  CHECK (check () == "");

  /* a request of just as many pages maps the retired one again (zero pages); one of another size does not */
  const MEMCTX_POOL_STATS s1 = stats ();
  again = memctx_pool_get_dedicated (MEMCTX_GENERAL, size, &resident);
  CHECK (again == h);
  CHECK (resident == 0);
  CHECK (p[0] == 0);
  CHECK (p[bytes - 1] == 0);
  CHECK (state_of (p) == MEMCTX_PAGE_HEAD);
  CHECK (state_of (p + 4096) == MEMCTX_PAGE_INNER);
  CHECK (state_of (p + bytes - 1) == MEMCTX_PAGE_INNER);
  s = stats ();
  CHECK (s.maps == s1.maps);
  CHECK (s.revivals == s1.revivals + 1);
  CHECK (s.retired_bytes == s1.retired_bytes - bytes);
  MEMCTX_HEAD *third = memctx_pool_get_dedicated (MEMCTX_GENERAL, 2 * MIB + 4096, &resident);
  REQUIRE (third != nullptr);
  CHECK (stats ().maps == s1.maps + 1);
  CHECK (state_of (other_addr) == MEMCTX_PAGE_DEAD);
  CHECK (check () == "");
  memctx_pool_put_dedicated (again);
  memctx_pool_put_dedicated (third);
  (void) memctx_pool_trim (0);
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
  CHECK (!is_arena_ptr (heap));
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
arena_free_unreadable (char *page_start, size_t bytes, void *stale)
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

  /* 5. the segment was retired: nothing can be read at the address at all */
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
      if (state_of (a) == MEMCTX_PAGE_DEAD)
	{
	  dead = a;
	}
    }
  REQUIRE (dead != nullptr);
  CHECK (!readable (dead + 4096 + 80));
  n = memctx_foreign_free_count ();
  CHECK (!memctx_free_checked (&tl_state, dead + 4096 + 80));
  CHECK (memctx_free_routed (&tl_state, dead + 4096 + 80) == 0);	/* the backend's to refuse: not the private heap's */
  CHECK (!memctx_ptr_is_live (&tl_state, dead + 4096 + 80));
  CHECK (!memctx_free_checked (&tl_state, addrs.back () + 4096 + 80));
  CHECK (memctx_foreign_free_count () == n + 3);

  /* 6. an arena's pointer: its free is refused and counted by its page, whatever became of its block */
  memctx_hook_set_cache_cap (CACHE_CAP);
  MEMCTX *row = memctx_create (nullptr, "arena", MEMCTX_ARENA, nullptr);
  REQUIRE (row != nullptr);
  char *v = (char *) memctx_alloc (row, 64);
  REQUIRE (v != nullptr);
  char *vblk = (char *) ((uintptr_t) v & ~(uintptr_t) (8 * KIB - 1));
  CHECK (is_arena_ptr (v));
  n = memctx_foreign_free_count ();
  CHECK (!arena_free_unreadable (vblk, 8 * KIB, v));	/* live: the arena's MEMCTX lies in the block too */
  memctx_reset (row);
  CHECK (!arena_free_unreadable (vblk, 8 * KIB, v));
  memctx_delete (row);
  CHECK (!arena_free_unreadable (vblk, 8 * KIB, v));	/* in the thread's cache */
  CHECK (!memctx_ptr_is_live (&tl_state, v));
  memctx_hook_set_cache_cap (0);
  memctx_thread_release (&tl_state);
  CHECK (!arena_free_unreadable (vblk, 8 * KIB, v));	/* in the pool */
  (void) memctx_pool_trim (0);
  /* its pages with the system: given back, or its whole segment retired */
  CHECK ((state_of (v) == MEMCTX_PAGE_DEAD ? memctx_free_checked (&tl_state, v) : arena_free_unreadable (vblk, 8 * KIB, v))
	 == false);
  CHECK (is_arena_ptr (v));
  CHECK (memctx_foreign_free_count () == n + 5);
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

  /* an ARENA context grows the same way */
  REQUIRE (memctx_init (&root, nullptr, "rows", MEMCTX_ARENA, nullptr) == NO_ERROR);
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

  /* the bypass size itself (1 MiB) is a context's: the largest block, all of it the chunk's (no header in it) */
  char *p = (char *) memctx_alloc (ctx, MIB);
  REQUIRE (p != nullptr);
  CHECK (order_of (p) == MEMCTX_MAX_ORDER);
  CHECK (((uintptr_t) p & (MIB - 1)) == 0);
  CHECK (stats ().dedicated == s0.dedicated);
  CHECK (memctx_mem_allocated (ctx, false) == 8 * KIB + MIB);
  CHECK (memctx_usable_size (p) == MIB);
  memset (p, 0x11, MIB);
  CHECK (memctx_ptr_is_live (&tl_state, p));
  CHECK (memctx_alloc (ctx, MIB + 1) == nullptr);	/* above the bypass size: the private heap's */

  /* above 1 MiB (the bypass raised): a segment of its own of just the pages the request needs, the chunk at its
   * first byte */
  memctx_Bypass_size = 8 * MIB;
  char *q = (char *) memctx_alloc (ctx, 5 * MIB - 100);
  REQUIRE (q != nullptr);
  CHECK (order_of (q) == MEMCTX_ORDER_DEDICATED);
  CHECK (((uintptr_t) q & (MIB - 1)) == 0);
  CHECK (stats ().dedicated == s0.dedicated + 1);
  CHECK (memctx_mem_allocated (ctx, false) == 8 * KIB + MIB + 5 * MIB);
  CHECK (memctx_usable_size (q) == 5 * MIB);
  q[0] = 1;
  q[5 * MIB - 1] = 1;
  CHECK (memctx_ptr_is_live (&tl_state, q));
  CHECK (!memctx_ptr_is_live (&tl_state, q + 4096));	/* no other address in it is a chunk */
  CHECK (!memctx_ptr_is_live (&tl_state, q + 3 * MIB));
  /* it grows in place while its pages hold it, and moves when they do not */
  CHECK (memctx_realloc (ctx, q, 5 * MIB) == q);
  char *moved = (char *) memctx_realloc (ctx, p, 2 * MIB);
  REQUIRE (moved != nullptr);
  CHECK (moved != p);
  CHECK (moved[MIB - 1] == 0x11);
  CHECK (stats ().dedicated == s0.dedicated + 2);
  CHECK (memctx_mem_allocated (ctx, false) == 8 * KIB + 5 * MIB + 2 * MIB);	/* the 1 MiB block went back */
  CHECK (!memctx_ptr_is_live (&tl_state, p));
  /* memctx_bypass_size 0 (SIZE_MAX here): nothing bypasses the contexts; a size no segment can be is refused */
  memctx_Bypass_size = SIZE_MAX;
  CHECK (!memctx_bypasses (SIZE_MAX));
  char *wide = (char *) memctx_alloc (ctx, 20 * MIB + 1);
  REQUIRE (wide != nullptr);
  CHECK (memctx_usable_size (wide) == 20 * MIB + 4096);
  CHECK (memctx_alloc (ctx, SIZE_MAX / 2 + 2) == nullptr);
  CHECK (memctx_alloc (ctx, SIZE_MAX - 5) == nullptr);
  memctx_free (wide);
  memctx_Bypass_size = 8 * MIB;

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
  CHECK (state_of (q) == MEMCTX_PAGE_DEAD);	/* retired: the backend's address still */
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
	    MEMCTX *c = memctx_create (nullptr, "worker", (rng () % 4 == 0) ? MEMCTX_ARENA : MEMCTX_GENERAL, nullptr);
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
	    /* a GENERAL context's chunks: an arena's memory is never freed one by one */
	    for (size_t j = 0; c->kind == MEMCTX_GENERAL && j < chunks.size (); j += 2)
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
  /* the purge task's periods, as short as they come, beside the trims: two threads retire and give back at once */
  std::atomic<size_t> purged { 0 };
  std::thread purger ([&] {
    while (!stop)
      {
	purged += memctx_pool_purge_period ();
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
  purger.join ();
  /* the trims above are counted by nobody (their caller would); the periods took theirs off the server's count */
  memctx_hook_server_cached_add ((INT64) purged.load ());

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
  MEMCTX *row = memctx_create (ctx, "count_row", MEMCTX_ARENA, nullptr);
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
  /* down to the allowance, the last block given back whole (1 MiB at most) */
  CHECK (stats ().resident_bytes <= std::min (resident, (size_t) 16 * MIB));
  CHECK (stats ().resident_bytes + MIB > std::min (resident, (size_t) 16 * MIB));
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

  /* an arena's address: no shortcut lets it pass -- each free of it comes to the tables, refused and counted */
  MEMCTX *row = memctx_create (nullptr, "short_arena", MEMCTX_ARENA, nullptr);
  REQUIRE (row != nullptr);
  char *v0 = (char *) memctx_alloc (row, 64);
  REQUIRE (v0 != nullptr);
  n = memctx_foreign_free_count ();
  CHECK_FALSE (memctx_free_checked (&tl_state, v0));
  CHECK_FALSE (memctx_free_checked (&tl_state, v0));
  CHECK (memctx_foreign_free_count () == n + 2);
  CHECK (tl_state.free_size == 0);
  memctx_delete (row);
  CHECK_FALSE (memctx_free_checked (&tl_state, v0));
  CHECK (memctx_foreign_free_count () == n + 3);
  memctx_thread_release (&tl_state);
  CHECK (check () == "");
}

TEST_CASE ("B14 the addresses of retired dedicated segments are kept up to a count", "[contract]")
{
  backend ();
  drain ();
  const int max = memctx_hook_retired_dedicated_max ();
  const int n = max + 3;
  const int general0 = memctx_hook_retired_count (MEMCTX_GENERAL, true);
  const int row0 = memctx_hook_retired_count (MEMCTX_ARENA, true);
  const MEMCTX_POOL_STATS s0 = stats ();
  const int spare0 = memctx_hook_spare_units ();
  std::vector<MEMCTX_HEAD *> heads;
  std::vector<char *> addrs;
  size_t resident;

  REQUIRE (general0 <= max);
  /* each of another size, none the size of a segment the cases before retired: every one takes a fresh address */
  for (int i = 0; i < n; i++)
    {
      MEMCTX_HEAD *h = memctx_pool_get_dedicated (MEMCTX_GENERAL, 11 * MIB + (size_t) (i + 1) * 4096, &resident);
      REQUIRE (h != nullptr);
      heads.push_back (h);
      addrs.push_back (memctx_hook_head_addr (h));
    }
  CHECK (stats ().maps == s0.maps + (uint64_t) n);
  for (MEMCTX_HEAD * h:heads)
    {
      memctx_pool_put_dedicated (h);
    }
  CHECK (stats ().retires == s0.retires);
  (void) memctx_pool_trim (0);
  MEMCTX_POOL_STATS s = stats ();
  CHECK (s.retires == s0.retires + (uint64_t) n);
  /* no more than the count stay; the ones retired first went back for good */
  CHECK (memctx_hook_retired_count (MEMCTX_GENERAL, true) == max);
  CHECK (s.unmaps == s0.unmaps + (uint64_t) (general0 + n - max));
  int kept = 0, gone = 0;
  for (char *a:addrs)
    {
      if (memctx_owns_ptr (a))
	{
	  kept++;
	  CHECK (state_of (a) == MEMCTX_PAGE_DEAD);
	  CHECK (memctx_free_routed (&tl_state, a + 80) == 0);
	}
      else
	{
	  gone++;
	  /* the limit: no longer the backend's address -- its free is the caller's other heap's */
	  CHECK (memctx_unit_of (a) == nullptr);
	  CHECK (memctx_free_routed (&tl_state, a + 80) == MEMCTX_FREE_FOREIGN);
	}
    }
  CHECK (kept + gone == n);
  CHECK (gone == n - max);	/* the ones the cases before retired were older still: they went first */
  /* the units of the segments that went are spare again */
  CHECK (memctx_hook_spare_units () > spare0);
  CHECK (check () == "");

  /* one of the kept sizes is mapped again at its address; one of a size that went takes a fresh address */
  size_t kept_size = 0, gone_size = 0;
  char *kept_addr = nullptr;
  for (int i = 0; i < n; i++)
    {
      if (memctx_owns_ptr (addrs[i]))
	{
	  kept_size = 11 * MIB + (size_t) (i + 1) * 4096;
	  kept_addr = addrs[i];
	}
      else
	{
	  gone_size = 11 * MIB + (size_t) (i + 1) * 4096;
	}
    }
  REQUIRE (kept_addr != nullptr);
  REQUIRE (gone_size != 0);
  const MEMCTX_POOL_STATS s1 = stats ();
  MEMCTX_HEAD *a = memctx_pool_get_dedicated (MEMCTX_GENERAL, kept_size, &resident);
  REQUIRE (a != nullptr);
  CHECK (memctx_hook_head_addr (a) == kept_addr);
  CHECK (stats ().maps == s1.maps);
  CHECK (stats ().revivals == s1.revivals + 1);
  MEMCTX_HEAD *b = memctx_pool_get_dedicated (MEMCTX_GENERAL, gone_size, &resident);
  REQUIRE (b != nullptr);
  CHECK (stats ().maps == s1.maps + 1);
  memctx_pool_put_dedicated (a);
  memctx_pool_put_dedicated (b);
  (void) memctx_pool_trim (0);
  CHECK (memctx_hook_retired_count (MEMCTX_GENERAL, true) == max);
  CHECK (check () == "");

  /* ARENA: the same count of its own -- the ones retired first go back for good, the rest keep their kind */
  heads.clear ();
  addrs.clear ();
  const uint64_t unmaps1 = stats ().unmaps;
  REQUIRE (row0 <= max);
  for (int i = 0; i < n; i++)
    {
      MEMCTX_HEAD *h = memctx_pool_get_dedicated (MEMCTX_ARENA, 7 * MIB + (size_t) (i + 1) * 4096, &resident);
      REQUIRE (h != nullptr);
      heads.push_back (h);
      addrs.push_back (memctx_hook_head_addr (h));
    }
  for (int i = 0; i < n; i++)
    {
      CHECK (is_arena_ptr (addrs[i] + 80));
      memctx_pool_put_dedicated (heads[i]);
    }
  (void) memctx_pool_trim (0);
  CHECK (memctx_hook_retired_count (MEMCTX_ARENA, true) == max);
  CHECK (memctx_hook_retired_count (MEMCTX_GENERAL, true) == max);	/* each kind counts its own */
  CHECK (stats ().unmaps == unmaps1 + (uint64_t) (row0 + n - max));
  const uint64_t refused = memctx_foreign_free_count ();
  kept = 0;
  gone = 0;
  for (char *a:addrs)
    {
      if (memctx_owns_ptr (a))
	{
	  kept++;
	  CHECK (is_arena_ptr (a + 80));
	  CHECK (memctx_free_routed (&tl_state, a + 80) == 0);
	}
      else
	{
	  gone++;
	  CHECK (memctx_unit_of (a) == nullptr);
	  CHECK (memctx_free_routed (&tl_state, a + 80) == MEMCTX_FREE_FOREIGN);
	}
    }
  CHECK (kept + gone == n);
  CHECK (gone == n - max);
  CHECK (memctx_foreign_free_count () == refused + (uint64_t) kept);
  CHECK (check () == "");
}

/* MAX-order blocks from the pool, written so that their pages are the server's */
static std::vector<MEMCTX_HEAD *>
take_mib (int kind, int n, size_t *resident_sum = nullptr)
{
  std::vector<MEMCTX_HEAD *> blocks;
  for (int i = 0; i < n; i++)
    {
      size_t resident;
      MEMCTX_HEAD *h = memctx_pool_get (kind, MEMCTX_MAX_ORDER, &resident);
      REQUIRE (h != nullptr);
      memset (memctx_hook_head_addr (h), 0x21, MIB);
      blocks.push_back (h);
      if (resident_sum != nullptr)
	{
	  *resident_sum += resident;
	}
    }
  return blocks;
}

static void
put_all (std::vector<MEMCTX_HEAD *> &blocks)
{
  for (size_t i = 0; i < blocks.size (); i += 64)
    {
      memctx_pool_put (blocks.data () + i, (int) std::min<size_t> (64, blocks.size () - i));
    }
}

TEST_CASE ("B15 a period of the purge task gives back what stayed free for all of it, and no more", "[contract]")
{
  backend ();
  drain ();
  (void) memctx_pool_purge_period ();	/* a period begins with nothing free that is the server's */
  const MEMCTX_POOL_STATS s0 = stats ();
  REQUIRE (s0.resident_bytes == 0);
  CHECK (s0.resident_low_bytes == 0);
  const INT64 cached0 = memctx_hook_server_cached_raw ();
  size_t given_total = 0, given;

  /* what a large query held comes back to the pool: 32 MiB */
  std::vector<MEMCTX_HEAD *> blocks = take_mib (MEMCTX_GENERAL, 32);
  std::vector<char *> addrs;
  for (MEMCTX_HEAD * h:blocks)
    {
      addrs.push_back (memctx_hook_head_addr (h));
    }
  put_all (blocks);
  CHECK (stats ().resident_bytes == 32 * MIB);
  /* the period it came back in: it was not free for all of that period */
  CHECK (memctx_pool_purge_period () == 0);
  CHECK (stats ().resident_bytes == 32 * MIB);
  CHECK (stats ().resident_low_bytes == 32 * MIB);

  /* periods in which the pool's memory comes and goes: nothing goes back, however much is free when they end */
  for (int period = 0; period < 5; period++)
    {
      size_t resident = 0;
      blocks = take_mib (MEMCTX_GENERAL, 32, &resident);
      CHECK (resident == 32 * MIB);	/* the pages still the server's are taken first */
      CHECK (stats ().resident_bytes == 0);
      CHECK (stats ().resident_low_bytes == 0);
      put_all (blocks);
      CHECK (memctx_pool_purge_period () == 0);
      CHECK (stats ().resident_bytes == 32 * MIB);
    }
  CHECK (stats ().maps == s0.maps + (stats ().segments - s0.segments) - (stats ().revivals - s0.revivals));
  CHECK (check () == "");

  /* a period that needed 20 MiB of it at most: the other 12 go back -- from the segment at the highest address
   * down, a segment from its low end up -- and the 20 stay */
  blocks = take_mib (MEMCTX_GENERAL, 20);
  CHECK (stats ().resident_low_bytes == 12 * MIB);
  put_all (blocks);
  given = memctx_pool_purge_period ();
  given_total += given;
  CHECK (given == 12 * MIB);
  CHECK (stats ().resident_bytes == 20 * MIB);
  CHECK (memctx_hook_server_cached_raw () == cached0 - (INT64) given_total);
  {
    std::vector<char *> order = addrs;
    auto seg_top = [&] (char *a) {
      char *top = a;
      for (char *b:addrs)
	{
	  if (memctx_hook_segment_of (b) == memctx_hook_segment_of (a) && b > top)
	    {
	      top = b;
	    }
	}
      return top;
    };
    std::sort (order.begin (), order.end (), [&] (char *a, char *b) {
      char *ta = seg_top (a), *tb = seg_top (b);
      return (ta != tb) ? ta > tb : a < b;
    });
    int wrong = 0;
    for (size_t i = 0; i < order.size (); i++)
      {
	/* given back: its pages say so -- or, its whole segment left with nothing, that the segment was retired in
	 * the same call */
	const int state = state_of (order[i] + 4096);
	wrong += (i < 12) ? (state != MEMCTX_PAGE_RETURNED && state != MEMCTX_PAGE_DEAD) : (state != MEMCTX_PAGE_FREE);
      }
    CHECK (wrong == 0);
  }
  CHECK (check () == "");

  /* a period nothing was needed in: all of it goes back, and the segments left with nothing retire in the same call */
  const uint64_t retires1 = stats ().retires;
  given = memctx_pool_purge_period ();
  given_total += given;
  CHECK (given == 20 * MIB);
  CHECK (stats ().resident_bytes == 0);
  CHECK (stats ().segments == s0.segments);
  CHECK (stats ().retires > retires1);
  CHECK (stats ().mapped_bytes == s0.mapped_bytes);
  CHECK (memctx_pool_purge_period () == 0);
  CHECK (check () == "");

  /* never more than the period's least: a block with more pages still the server's than that stays whole */
  blocks = take_mib (MEMCTX_GENERAL, 1);
  put_all (blocks);
  CHECK (memctx_pool_purge_period () == 0);	/* came back in this period */
  {
    size_t resident;
    MEMCTX_HEAD *small = memctx_pool_get (MEMCTX_GENERAL, 1, &resident);
    REQUIRE (small != nullptr);
    CHECK (resident == 8 * KIB);
    CHECK (stats ().resident_low_bytes == MIB - 8 * KIB);
    memctx_pool_put (&small, 1);
  }
  CHECK (stats ().resident_bytes == MIB);	/* one block of 1 MiB again */
  CHECK (memctx_pool_purge_period () == 0);	/* 1 MiB does not fit in the 1016 KiB nothing needed */
  CHECK (stats ().resident_bytes == MIB);
  given = memctx_pool_purge_period ();	/* a period that needed none of it */
  given_total += given;
  CHECK (given == MIB);
  CHECK (stats ().resident_bytes == 0);

  /* a dedicated segment nobody holds: the same rule, and it is retired whole */
  {
    size_t resident;
    const MEMCTX_POOL_STATS s1 = stats ();
    MEMCTX_HEAD *d = memctx_pool_get_dedicated (MEMCTX_GENERAL, 3 * MIB, &resident);
    REQUIRE (d != nullptr);
    char *p = memctx_hook_head_addr (d);
    memset (p, 0x44, 3 * MIB);
    memctx_pool_put_dedicated (d);
    CHECK (stats ().resident_bytes == 3 * MIB);
    CHECK (memctx_pool_purge_period () == 0);
    CHECK (stats ().dedicated == s1.dedicated + 1);
    CHECK (state_of (p) == MEMCTX_PAGE_FREE);
    given = memctx_pool_purge_period ();
    given_total += given;
    CHECK (given == 3 * MIB);
    CHECK (stats ().dedicated == s1.dedicated);
    CHECK (state_of (p) == MEMCTX_PAGE_DEAD);
    CHECK (!readable (p));
  }
  CHECK (memctx_hook_server_cached_raw () == cached0 - (INT64) given_total);
  /* the blocks came from the pool directly, counted by no thread: put the server's count back where it was */
  memctx_hook_server_cached_add ((INT64) given_total);
  CHECK (check () == "");
}

TEST_CASE ("B16 a thread gives nothing back where the purge task runs", "[contract]")
{
  backend ();
  drain ();
  (void) memctx_pool_purge_period ();
  const size_t spike = 40;
  const INT64 cached0 = memctx_hook_server_cached_raw ();

  for (int task = 1; task >= 0; task--)
    {
      memctx_hook_set_purge_task (task);
      MEMCTX *ctx = memctx_create (nullptr, "spike", MEMCTX_GENERAL, nullptr);
      REQUIRE (ctx != nullptr);
      for (size_t i = 0; i < spike; i++)
	{
	  char *p = (char *) memctx_alloc (ctx, MIB - 4096);
	  REQUIRE (p != nullptr);
	  memset (p, 0x55, MIB - 4096);
	}
      memctx_delete (ctx);
      const size_t before = stats ().resident_bytes;
      CHECK (before >= (spike - 1) * MIB);	/* 1 MiB blocks are past the thread's cap: they went to the pool */
      CHECK (tl_state.pool_dirty);
      memctx_thread_trim (&tl_state);	/* the end of the query */
      CHECK (!tl_state.pool_dirty);
      if (task)
	{
	  /* the pool is the task's: nothing went back */
	  CHECK (stats ().resident_bytes == before);
	  CHECK (memctx_server_mem_cached () >= before);
	  /* ... until a period nothing needed it in */
	  (void) memctx_pool_purge_period ();
	  CHECK (memctx_pool_purge_period () == before);
	  CHECK (stats ().resident_bytes == 0);
	}
      else
	{
	  /* no task (SA, a server before its daemons start): the thread trims the pool to its allowance */
	  CHECK (stats ().resident_bytes <= 16 * MIB);
	  CHECK (stats ().resident_bytes > 0);
	}
    }
  /* everything goes back: the server's count of memory kept outside contexts is where it was, whether the task, the
   * thread at its query's end or this last trim (whose caller takes what it returns off the count) gave it back */
  memctx_thread_release (&tl_state);
  memctx_hook_server_cached_add (-(INT64) memctx_pool_trim (0));
  CHECK (stats ().resident_bytes == 0);
  CHECK ((INT64) memctx_server_mem_cached () == cached0);

  /* when the task is due: at its interval, never within a second of its last period, never with the interval 0 */
  CHECK (!memctx_purge_due (0, 100000));
  CHECK (memctx_purge_due (10000, 100000));
  CHECK (!memctx_purge_due (10000, 100500));	/* woken ahead of its interval, too soon */
  CHECK (!memctx_purge_due (0, 200000));
  CHECK (memctx_purge_due (10000, 101000));
  CHECK (memctx_purge_due (1000, 102000));
  memctx_purge_wakeup ();	/* no task: nothing to wake */
  CHECK (check () == "");
}

TEST_CASE ("B17 a late free of a large chunk whose block now holds small chunks reads nothing before the block", "[defect]")
{
  backend ();
  drain ();
  memctx_hook_set_cache_cap (CACHE_CAP);
  MEMCTX *ctx = memctx_create (nullptr, "reuse", MEMCTX_GENERAL, nullptr);
  REQUIRE (ctx != nullptr);

  /* two large chunks of 32 KiB next to each other: the lower one stays, so what lies before the upper one is memory
   * of the test's own */
  std::vector<char *> larges;
  char *lo = nullptr, *hi = nullptr;
  for (int i = 0; i < 16 && hi == nullptr; i++)
    {
      char *p = (char *) memctx_alloc (ctx, 32 * KIB);
      REQUIRE (p != nullptr);
      for (char *q:larges)
	{
	  if (q + 32 * KIB == p || p + 32 * KIB == q)
	    {
	      lo = std::min (p, q);
	      hi = std::max (p, q);
	    }
	}
      larges.push_back (p);
    }
  REQUIRE (hi != nullptr);
  CHECK (order_of (hi) == 3);
  for (char *q:larges)
    {
      if (q != lo && q != hi)
	{
	  memctx_free (q);
	}
    }
  /* the upper chunk goes: its block is the first the thread hands out for that order again */
  memctx_free (hi);
  CHECK (!memctx_ptr_is_live (&tl_state, hi));

  /* the context grows by small chunks until it takes that block (8, 16, then 32 KiB) to carve them from */
  bool taken = false;
  for (int i = 0; i < 64 && !taken; i++)
    {
      char *c = (char *) memctx_alloc (ctx, 2000);
      REQUIRE (c != nullptr);
      taken = (c >= hi && c < hi + 32 * KIB);
    }
  REQUIRE (taken);
  CHECK (state_of (hi) == MEMCTX_PAGE_HEAD);
  CHECK (order_of (hi) == 3);

  /* the eight bytes before the block: made to look like the header of a chunk of the context's epoch (they are the
   * end of the lower chunk -- any value's bytes may be there) */
  MEMCTX_CHUNK forged = { 3, 0x4c56, ctx->epoch };
  memcpy (hi - sizeof (forged), &forged, sizeof (forged));

  /* the late free of the large chunk: refused and counted, nothing pushed onto a free list */
  const uint64_t n = memctx_foreign_free_count ();
  void *const list3 = ctx->freelist[3];
  CHECK (!memctx_ptr_is_live (&tl_state, hi));
  CHECK (memctx_ptr_context (&tl_state, hi) == nullptr);
  CHECK (!memctx_free_checked (&tl_state, hi));
  CHECK (memctx_foreign_free_count () == n + 1);
  CHECK (ctx->freelist[3] == list3);
  /* ... also with the pages before the block unreadable: nothing is read there */
  CHECK (!free_unreadable (lo, 32 * KIB, hi));
  CHECK (memctx_foreign_free_count () == n + 2);
  /* the same for any address in the block's header; the first chunk of the block is still a chunk */
  CHECK (!memctx_free_checked (&tl_state, hi + 16));
  CHECK (!memctx_free_checked (&tl_state, hi + 64));
  CHECK (memctx_foreign_free_count () == n + 4);
  char *first = hi + MEMCTX_GENERAL_DATA_OFFSET + MEMCTX_CHUNK_HEADER_SIZE;
  CHECK (memctx_ptr_context (&tl_state, first) == ctx);
  CHECK (memctx_free_checked (&tl_state, first));
  CHECK (memctx_foreign_free_count () == n + 4);

  /* a chunk that happens to start right after an 8 KiB boundary inside a larger block is still a chunk: the inline
   * path leaves such an address to the slow one, which looks at the block it lies in */
  int near_boundary = 0;
  for (int i = 0; i < 2000; i++)
    {
      char *c = (char *) memctx_alloc (ctx, 16);
      REQUIRE (c != nullptr);
      if (((uintptr_t) c & (8 * KIB - 1)) < MEMCTX_GENERAL_DATA_OFFSET + MEMCTX_CHUNK_HEADER_SIZE && order_of (c) >= 2
	  && ((uintptr_t) c & ((4096u << order_of (c)) - 1)) >= 8 * KIB)
	{
	  near_boundary++;
	  CHECK (memctx_ptr_context (&tl_state, c) == ctx);
	  CHECK (memctx_free_checked (&tl_state, c));
	  CHECK (memctx_alloc (ctx, 16) == c);
	}
    }
  CHECK (near_boundary > 0);
  CHECK (memctx_foreign_free_count () == n + 4);

  memctx_delete (ctx);
  drain ();
  CHECK (check () == "");
}
