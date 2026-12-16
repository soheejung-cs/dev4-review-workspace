/*
 * CBRD-28848 phase 1 -- micro-benchmark: memory contexts (src/base/memory_context.c) against the lea private heap
 * (src/heaplayers/lea_heap.c, hl_lea_alloc/hl_lea_free on a registered heap) for the allocation patterns the executor
 * produces.  Not a contract: every case passes; it prints one line per pattern
 *
 *   BENCH <pattern> lea_ns=<median ns/op> memctx_ns=<median ns/op> ratio=<memctx/lea>
 *
 * Meaningful only with optimization: run with --cflags "-O2 -finline -finline-functions" (unitseam compiles with -O0
 * -fno-inline otherwise), then run unit.bin a few times and take the medians.  Each pattern runs REPS timed loops after
 * one warm-up loop; the median of the loops is printed.  The contexts use the server defaults (thread cache 1 MiB,
 * memctx_bypass_size 1 MiB); a request the context refuses (above 1 MiB) falls back to a lea heap of its own and a
 * release goes where the pointer came from (memctx_owns_ptr ()), as db_private_alloc/free () do -- so the large
 * patterns measure the refusal on top of the private heap.  lea uses glibc for its segments and for requests of
 * 256 KiB and more, as in the server.  Touch variants fill the allocation (memset), so page faults on fresh or
 * returned memory are counted.  lea and the context run in alternating rounds (one warm-up loop each first).
 *
 *   small_pair      alloc + free, 16..256 B cycling (GENERAL free list vs dlmalloc small bins)
 *   small_batch     64 allocs (16..256 B) then 64 frees
 *   medium_pair     alloc + fill + free, 1..64 KiB cycling (GENERAL large chunks above 8 KiB)
 *   near_1m         alloc + fill + free, 256 KiB .. 1 MiB cycling: the largest requests a context serves
 *   near_1m_live4   the same sizes with 4 values alive at a time (a free does not hand its memory to the next request)
 *   medium_live4    medium_pair's sizes with 4 values alive at a time
 *   near_1m_trim16  the same with the end of a query every 16 operations: lea clears its heap as the server does at
 *                   the end of a request (glibc keeps what it gets back), the context trims (memctx_thread_trim ():
 *                   the runs that do not fit the 1 MiB kept cache go back to the system and fault in again)
 *   large_2m        alloc + free, 2 MiB repeated; large_2m_touch filled (refused by the context: the private heap)
 *   large_8m        alloc + free, 8 MiB repeated; large_8m_touch filled (likewise)
 *   large_random    alloc + fill + free, 1..16 MiB random (fixed seed; nearly all above the threshold)
 *   mixed           random 80% 16..256 B, 15% 1..64 KiB, 5% 1..4 MiB, a window of 256 live pointers
 *   row_reset       per row 17 allocs (8..64 B and one 200 B string): lea frees each, memctx resets a ROW context
 *   row_free_each   the same rows, memctx frees each into a GENERAL context
 *   rt_pair_<size>  (B5) one size at a time, taken and released (a byte written, not the whole value): what one
 *                   request of that size costs the allocator alone -- a size class below 16 KiB, a block of its own
 *                   above; rt_scatter: 4,096 values of 2 KiB live over many blocks, released and taken again in
 *                   random order -- every release lands in another block than the one before it
 *   rt_*            (B4) the same patterns with the releases routed as db_private_free () routes them: one lookup of
 *                   what the address is, then the inline free -- the hot path of the server; the others release
 *                   through memctx_free (), the out of line entry
 *
 * Real code: memory_context.c (unit under test), lea_heap.c (+ malloc_2_8_3.c).  Faked: memctx_get_thread_state ()
 * (thread_local state), memctx_check_failed ().  MEMCTX_BENCH_SMAPS set: the touch variants print the transparent huge
 * pages behind their first allocation; MEMCTX_BENCH_THREAD_CACHE_MIB: the kept cache of the thread in MiB.
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "memory_context.h"
#include "error_code.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static thread_local MEMCTX_THREAD tl_state;

MEMCTX_THREAD *
memctx_get_thread_state (cubthread::entry *)
{
  return &tl_state;
}

void
memctx_check_failed (const char *what, const void *where)
{
  fprintf (stderr, "memctx check failed: %s %p\n", what, where);
}

static const int REPS = 7;

/* the server defaults; MEMCTX_BENCH_THREAD_CACHE_MIB=<n> sets memctx_thread_cache_size (near_1m_trim16 depends on it) */
static size_t
thread_cache_size ()
{
  const char *mib = getenv ("MEMCTX_BENCH_THREAD_CACHE_MIB");
  return (mib != nullptr) ? ((size_t) atoi (mib) << 20) : ((size_t) 1 << 20);
}

static void
backend ()
{
#if defined (MEMCTX_PAGE_SHIFT)
  /* the redesigned backend (segments mapped as needed): no range to reserve */
  static const MEMCTX_CONFIG config = { true, thread_cache_size (), (size_t) 1 << 20 };
#else
  static const MEMCTX_CONFIG config = { true, (size_t) 16 << 30, thread_cache_size (), (size_t) 1 << 20 };
#endif
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  static bool printed = false;
  REQUIRE (once);
  if (!printed)
    {
      /* the measurement contract is the distribution's environment: cubrid.sh exports MALLOC_TRIM_THRESHOLD_=0, which
       * also keeps glibc's mmap threshold at 128 KiB (lea's requests of 256 KiB and more go to glibc) */
      const char *trim = getenv ("MALLOC_TRIM_THRESHOLD_");
      printf ("BENCH_ENV MALLOC_TRIM_THRESHOLD_=%s memctx_thread_cache_size=%zu\n", (trim != nullptr) ? trim : "(unset)",
	      config.thread_cache_size);
      printed = true;
    }
}

static double
now_ns ()
{
  return (double) std::chrono::duration_cast<std::chrono::nanoseconds> (std::chrono::steady_clock::now ()
	 .time_since_epoch ()).count ();
}

/* the allocation used: written in full, as a value or an array is.  (A write per page at one offset maps every write
 * of a physically contiguous run to a few cache sets, which measures the page layout, not the allocator.)  Page
 * faults on fresh or returned memory are counted. */
static void
touch (void *p, size_t size)
{
  memset (p, 1, size);
}

static uint64_t g_rng;

static uint64_t
rnd ()
{
  g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
  return g_rng >> 33;
}

/* an allocator under test: lea on a registered heap, or a context */
struct alloc_if
{
  virtual void *alloc (size_t size) = 0;
  virtual void release (void *p) = 0;
  virtual void end_row () {}
  virtual void end_query () {}
  virtual ~alloc_if () {}
};

struct lea_alloc : alloc_if
{
  UINTPTR heap;
  lea_alloc () : heap (hl_register_lea_heap ()) {}
  ~lea_alloc ()
  {
    hl_unregister_lea_heap (heap);
  }
  void *alloc (size_t size) override
  {
    return hl_lea_alloc (heap, size);
  }
  void release (void *p) override
  {
    hl_lea_free (heap, p);
  }
  void end_query () override
  {
    /* the server clears the private heap at the end of every request (css_internal_request_handler ()) */
    hl_clear_lea_heap (heap);
  }
};

/* a context inside a switched window, as db_private_alloc/free () use it: a refused request (above
 * memctx_bypass_size) takes the private heap, and a release is routed by the pointer's address */
struct ctx_alloc : alloc_if
{
  MEMCTX root;
  MEMCTX *ctx;
  bool row;
  UINTPTR heap;
  explicit ctx_alloc (MEMCTX_KIND kind) : ctx (nullptr), row (kind == MEMCTX_ARENA), heap (hl_register_lea_heap ())
  {
    REQUIRE (memctx_init (&root, nullptr, "bench", MEMCTX_GENERAL, nullptr) == NO_ERROR);
    ctx = row ? memctx_create (&root, "bench_row", MEMCTX_ARENA, nullptr) : &root;
    REQUIRE (ctx != nullptr);
  }
  ~ctx_alloc ()
  {
    memctx_delete (&root);
    memctx_thread_trim (&tl_state);
    hl_unregister_lea_heap (heap);
  }
  void *alloc (size_t size) override
  {
    void *p = memctx_alloc (ctx, size);
    return (p != nullptr) ? p : hl_lea_alloc (heap, size);
  }
  void release (void *p) override
  {
    if (memctx_owns_ptr (p))
      {
	memctx_free (p);
      }
    else
      {
	hl_lea_free (heap, p);
      }
  }
  void end_query () override
  {
    memctx_thread_trim (&tl_state);
  }
  void end_row () override
  {
    if (row)
      {
	memctx_reset (ctx);
      }
  }
};

/* a context whose releases take db_private_free ()'s own path: the address is asked what it is (one lookup), and the
 * inline free settles it -- where ctx_alloc's memctx_free () is the out of line call other callers make */
struct routed_alloc : ctx_alloc
{
  explicit routed_alloc (MEMCTX_KIND kind) : ctx_alloc (kind) {}
  void release (void *p) override
  {
#if defined (MEMCTX_PAGE_SHIFT)
    if (memctx_free_routed (&tl_state, p) != MEMCTX_FREE_FOREIGN)
      {
	return;
      }
#else
    const int slot = memctx_ptr_slot (p);
    if (slot != MEMCTX_SLOT_OUTSIDE)
      {
	(void) memctx_free_in_slot (&tl_state, p, slot);
	return;
      }
#endif
    hl_lea_free (heap, p);
  }
};

typedef double (*pattern_fn) (alloc_if & a);	/* returns ns per op of one timed loop */

static double
median (std::vector<double> v)
{
  std::sort (v.begin (), v.end ());
  return v[v.size () / 2];
}

/* lea and the context run in alternating rounds, so a change of the machine's load reaches both alike.
 * MEMCTX_BENCH_ONLY=<pattern> runs that pattern alone, and MEMCTX_BENCH_ARM=lea|memctx one of its two arms -- for a
 * count of instructions (perf stat -e instructions:u), which a loaded host does not move as it moves the times. */
template <typename CTX>
static void
report_with (const char *name, pattern_fn f, MEMCTX_KIND kind)
{
  std::vector<double> lea_loops, ctx_loops;
  const char *only = getenv ("MEMCTX_BENCH_ONLY"), *arm = getenv ("MEMCTX_BENCH_ARM");
  if (only != nullptr && strcmp (only, name) != 0)
    {
      return;
    }
  lea_alloc a;
  CTX c (kind);

  if (arm != nullptr)
    {
      alloc_if & one = (strcmp (arm, "lea") == 0) ? (alloc_if &) a : (alloc_if &) c;
      std::vector<double> loops;
      (void) f (one);
      for (int i = 0; i < REPS; i++)
	{
	  loops.push_back (f (one));
	}
      printf ("BENCH1 %-15s %s_ns=%10.1f\n", name, arm, median (loops));
      fflush (stdout);
      return;
    }

  /* warm-up: first-touch faults and cache fills are not the steady state */
  (void) f (a);
  (void) f (c);
  for (int i = 0; i < REPS; i++)
    {
      lea_loops.push_back (f (a));
      ctx_loops.push_back (f (c));
    }
  double lea_ns = median (lea_loops), ctx_ns = median (ctx_loops);
  printf ("BENCH %-15s lea_ns=%10.1f memctx_ns=%10.1f ratio=%5.2f\n", name, lea_ns, ctx_ns, ctx_ns / lea_ns);
  fflush (stdout);
}

static void
report (const char *name, pattern_fn f, MEMCTX_KIND kind = MEMCTX_GENERAL)
{
  report_with<ctx_alloc> (name, f, kind);
}

/* the same pattern with db_private_free ()'s routing for the releases */
static void
report_routed (const char *name, pattern_fn f, MEMCTX_KIND kind = MEMCTX_GENERAL)
{
  report_with<routed_alloc> (name, f, kind);
}

/* ---- patterns ---- */

static double
p_small_pair (alloc_if & a)
{
  const int n = 1000000;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      size_t sz = 16 + (size_t) (i % 16) * 16;
      char *p = (char *) a.alloc (sz);
      p[0] = (char) i;
      a.release (p);
    }
  return (now_ns () - t0) / n;
}

static double
p_small_batch (alloc_if & a)
{
  const int rounds = 20000;
  char *ptrs[64];
  double t0 = now_ns ();
  for (int r = 0; r < rounds; r++)
    {
      for (int i = 0; i < 64; i++)
	{
	  ptrs[i] = (char *) a.alloc (16 + (size_t) ((i + r) % 16) * 16);
	  ptrs[i][0] = (char) i;
	}
      for (int i = 0; i < 64; i++)
	{
	  a.release (ptrs[i]);
	}
    }
  return (now_ns () - t0) / (rounds * 64);
}

static double
p_medium_pair (alloc_if & a)
{
  static const size_t sizes[] = { 1024, 2048, 4096, 8192, 16384, 32768, 65536 };
  const int n = 70000;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      size_t sz = sizes[i % 7];
      char *p = (char *) a.alloc (sz);
      touch (p, sz);
      a.release (p);
    }
  return (now_ns () - t0) / n;
}

static double
near_1m (alloc_if & a, int per_query)
{
  static const size_t sizes[] = { (size_t) 256 << 10, (size_t) 512 << 10, (size_t) 768 << 10, (size_t) 1 << 20 };
  const int n = 2000;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      size_t sz = sizes[i % 4];
      char *p = (char *) a.alloc (sz);
      touch (p, sz);
      a.release (p);
      if (per_query > 0 && (i + 1) % per_query == 0)
	{
	  a.end_query ();
	}
    }
  return (now_ns () - t0) / n;
}

static double
p_near_1m (alloc_if & a)
{
  return near_1m (a, 0);
}

static double
p_near_1m_trim16 (alloc_if & a)
{
  return near_1m (a, 16);
}

/* sizes cycled with `live` values alive at a time: the value made `live` requests ago is released before the next */
static double
cycle_live (alloc_if & a, const size_t * sizes, int nsizes, int live, int n)
{
  void *ring[8] = { };
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      size_t sz = sizes[i % nsizes];
      int k = i % live;
      if (ring[k] != nullptr)
	{
	  a.release (ring[k]);
	}
      char *p = (char *) a.alloc (sz);
      touch (p, sz);
      ring[k] = p;
    }
  for (int k = 0; k < live; k++)
    {
      if (ring[k] != nullptr)
	{
	  a.release (ring[k]);
	}
    }
  return (now_ns () - t0) / n;
}

static double
p_near_1m_live4 (alloc_if & a)
{
  static const size_t sizes[] = { (size_t) 256 << 10, (size_t) 512 << 10, (size_t) 768 << 10, (size_t) 1 << 20 };
  return cycle_live (a, sizes, 4, 4, 2000);
}

static double
p_medium_live4 (alloc_if & a)
{
  static const size_t sizes[] = { 1024, 2048, 4096, 8192, 16384, 32768, 65536 };
  return cycle_live (a, sizes, 7, 4, 70000);
}

/* MEMCTX_BENCH_SMAPS set: the transparent huge pages backing the mapping of p, in kB (where the touch costs differ) */
static long
thp_kb (const void *p)
{
  FILE *f = fopen ("/proc/self/smaps", "r");
  char line[512];
  unsigned long lo = 0, hi = 0;
  long kb = -1;
  bool in = false;

  while (f != nullptr && fgets (line, sizeof (line), f) != nullptr)
    {
      unsigned long a, b;
      if (sscanf (line, "%lx-%lx ", &a, &b) == 2 && strchr (line, ':') != nullptr && strchr (line, '-') < strchr (line, ' '))
	{
	  lo = a;
	  hi = b;
	  in = ((uintptr_t) p >= lo && (uintptr_t) p < hi);
	}
      else if (in && strncmp (line, "AnonHugePages:", 14) == 0)
	{
	  kb = strtol (line + 14, nullptr, 10);
	}
    }
  if (f != nullptr)
    {
      fclose (f);
    }
  return kb;
}

static double
large_same (alloc_if & a, size_t sz, bool do_touch, int n)
{
  static int reported = 0;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      char *p = (char *) a.alloc (sz);
      if (do_touch)
	{
	  touch (p, sz);
	  if (i == 0 && getenv ("MEMCTX_BENCH_SMAPS") != nullptr && reported++ < 64)
	    {
	      printf ("SMAPS %s %zu MiB at %p: AnonHugePages %ld kB\n",
		      (dynamic_cast<ctx_alloc *> (&a) != nullptr) ? "memctx" : "lea", sz >> 20, (void *) p, thp_kb (p));
	    }
	}
      else
	{
	  p[0] = 1;
	}
      a.release (p);
    }
  return (now_ns () - t0) / n;
}

static double
p_large_2m (alloc_if & a)
{
  return large_same (a, (size_t) 2 << 20, false, 20000);
}

static double
p_large_2m_touch (alloc_if & a)
{
  return large_same (a, (size_t) 2 << 20, true, 400);
}

static double
p_large_8m (alloc_if & a)
{
  return large_same (a, (size_t) 8 << 20, false, 20000);
}

static double
p_large_8m_touch (alloc_if & a)
{
  return large_same (a, (size_t) 8 << 20, true, 100);
}

static double
p_large_random (alloc_if & a)
{
  const int n = 100;
  g_rng = 12345;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      size_t sz = ((size_t) 1 << 20) + (size_t) (rnd () % ((size_t) 15 << 20));
      char *p = (char *) a.alloc (sz);
      touch (p, sz);
      a.release (p);
    }
  return (now_ns () - t0) / n;
}

static double
p_mixed (alloc_if & a)
{
  const int n = 200000;
  void *live[256] = { };
  g_rng = 777;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      uint64_t r = rnd () % 100;
      size_t sz = (r < 80) ? 16 + (size_t) (rnd () % 241)
	: (r < 95) ? 1024 + (size_t) (rnd () % (63 * 1024)) : ((size_t) 1 << 20) + (size_t) (rnd () % ((size_t) 3 << 20));
      int slot = (int) (rnd () % 256);
      if (live[slot] != nullptr)
	{
	  a.release (live[slot]);
	}
      live[slot] = a.alloc (sz);
      ((char *) live[slot])[0] = 1;
    }
  for (int s = 0; s < 256; s++)
    {
      if (live[s] != nullptr)
	{
	  a.release (live[s]);
	}
    }
  return (now_ns () - t0) / n;
}

static double
rows (alloc_if & a)
{
  const int nrows = 100000;
  void *ptrs[17];
  double t0 = now_ns ();
  for (int r = 0; r < nrows; r++)
    {
      for (int i = 0; i < 16; i++)
	{
	  ptrs[i] = a.alloc (8 + (size_t) ((i * 7 + r) % 57));
	  ((char *) ptrs[i])[0] = 1;
	}
      ptrs[16] = a.alloc (200);
      memset (ptrs[16], 'x', 200);
      if (dynamic_cast<ctx_alloc *> (&a) != nullptr && (dynamic_cast<ctx_alloc &> (a)).row)
	{
	  a.end_row ();
	}
      else
	{
	  for (int i = 0; i < 17; i++)
	    {
	      a.release (ptrs[i]);
	    }
	}
    }
  return (now_ns () - t0) / nrows;
}

TEST_CASE ("B1 small and medium", "[bench]")
{
  backend ();
  report ("small_pair", p_small_pair);
  report ("small_batch", p_small_batch);
  report ("medium_pair", p_medium_pair);
  report ("medium_live4", p_medium_live4);
  report ("near_1m", p_near_1m);
  report ("near_1m_live4", p_near_1m_live4);
  report ("near_1m_trim16", p_near_1m_trim16);
  CHECK (tl_state.live_contexts == 0);
}

TEST_CASE ("B2 large", "[bench]")
{
  backend ();
  report ("large_2m", p_large_2m);
  report ("large_2m_touch", p_large_2m_touch);
  report ("large_8m", p_large_8m);
  report ("large_8m_touch", p_large_8m_touch);
  report ("large_random", p_large_random);
  CHECK (tl_state.live_contexts == 0);
}

TEST_CASE ("B3 mixed and rows", "[bench]")
{
  backend ();
  report ("mixed", p_mixed);
  report ("row_reset", rows, MEMCTX_ARENA);
  report ("row_free_each", rows, MEMCTX_GENERAL);
  CHECK (tl_state.live_contexts == 0);
}

template <size_t SIZE>
static double
p_pair_of (alloc_if & a)
{
  const int n = 200000;
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      char *p = (char *) a.alloc (SIZE);
      p[0] = (char) i;
      a.release (p);
    }
  return (now_ns () - t0) / n;
}

static double
p_scatter (alloc_if & a)
{
  const int n = 200000, live_n = 4096;
  static void *live[4096];
  g_rng = 4242;
  for (int s = 0; s < live_n; s++)
    {
      live[s] = a.alloc (2000);
    }
  double t0 = now_ns ();
  for (int i = 0; i < n; i++)
    {
      int slot = (int) (rnd () % live_n);
      a.release (live[slot]);
      live[slot] = a.alloc (2000);
      ((char *) live[slot])[0] = 1;
    }
  double t1 = now_ns ();
  for (int s = 0; s < live_n; s++)
    {
      a.release (live[s]);
    }
  return (t1 - t0) / n;
}

TEST_CASE ("B5 one size at a time", "[bench]")
{
  backend ();
  report_routed ("rt_pair_1k", p_pair_of<1024>);
  report_routed ("rt_pair_8k", p_pair_of<8192>);
  report_routed ("rt_pair_16k", p_pair_of<16384>);
  report_routed ("rt_pair_32k", p_pair_of<32768>);
  report_routed ("rt_pair_64k", p_pair_of<65536>);
  report_routed ("rt_pair_256k", p_pair_of<262144>);
  report_routed ("rt_pair_1m", p_pair_of<1048576>);
  report_routed ("rt_scatter", p_scatter);
  CHECK (tl_state.live_contexts == 0);
}

TEST_CASE ("B4 the frees as db_private_free routes them", "[bench]")
{
  backend ();
  report_routed ("rt_small_pair", p_small_pair);
  report_routed ("rt_small_batch", p_small_batch);
  report_routed ("rt_medium_pair", p_medium_pair);
  report_routed ("rt_mixed", p_mixed);
  report_routed ("rt_row_reset", rows, MEMCTX_ARENA);
  report_routed ("rt_row_free_each", rows, MEMCTX_GENERAL);
  CHECK (tl_state.live_contexts == 0);
}
