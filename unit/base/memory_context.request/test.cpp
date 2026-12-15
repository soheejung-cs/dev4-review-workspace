/*
 * CBRD-28848 phase 3 -- the request context (src/base/memory_context.c, server).
 *
 * A bracket (net_server_request (), a parallel task, SA's outermost enter_server ()) makes the thread's request context
 * its base and current; the outermost end resets it (a new epoch) and trims the thread.  A GENERAL chunk carries the
 * epoch it was carved in; a free on a thread that does not own the chunk's context, or of an older epoch, does nothing
 * but count.  A thread entry going back to its pool gives its request context and its cached runs back.
 *
 *   Q1  [contract] a bracket: base = current = the request context (made once, TRACKED|REQUEST), its chunks carry its
 *       epoch; the end resets it (new epoch, blocks beyond the first to the cache, free lists empty), base and current
 *       NULL; the next bracket takes the same context back
 *   Q2  [contract] depth: a nested begin/end (SA's method call) only counts -- the outer request's memory stays; the
 *       outermost end resets.  An end with no begin is reported (debug) and changes nothing
 *   Q3  [contract] a late free (after the request's end, its address not carved again) does nothing, counted; the
 *       context's free list is untouched.  A late realloc is refused (NULL), counted
 *   Q3b [contract] (the limit) an address carved again in the current epoch reads the new chunk's header: a late free
 *       of it frees the new chunk -- as a late free into a cleared private heap did
 *   Q4  [contract] another thread's free and realloc of a context's chunk do nothing (pthread), counted; the owner then
 *       frees it
 *   Q4b [contract] (PR#9229 review, r4924474575) a free, a liveness test and a realloc on another thread never read
 *       the owner's MEMCTX: with the context's storage made unreadable (as its owner's stack frame may be gone) they
 *       are refused by the thread the block header names, counted, without a fault
 *   Q5  [contract] memctx_request_context=no: a bracket leaves base NULL (the private heap), the depth still counts
 *   Q6  [contract] memctx_thread_release () (retire): the request context deleted, every kept and pending run back to
 *       the system, the thread holds nothing and its counts are flushed; the next bracket makes a new one
 *   Q7  [contract] memctx_request_max_chunk: the request context refuses a large chunk above it (the private heap takes
 *       it), another context does not; the size classes always stay
 *   Q8  [contract] memctx_init_lazy (): unused it is no context (no block, not counted, serial 0) and its delete does
 *       nothing; a child under it, or an allocation from it, sets it up
 *   Q9  [contract] the conf-based reservation: base = min (RAM, cgroup) - data - log buffers; reserve = max (base,
 *       2 x explicit L) in [1 GB, 1 TB], rounded up to 4 MiB; explicit reserve overrides; L = max (base / 2, 1 GB)
 *   D2  [contract] (debug) a bracket's chunks are counted live and the reset zeroes the count; a window left switched
 *       at the end of a request and a bracket ended twice are reported
 *
 * Real code: memory_context.c (unit under test).  Faked: memctx_get_thread_state () (a thread_local state),
 * memctx_check_failed () (counts), memctx_debug_log_bypass () (no log).  The range is reserved once for the process
 * (256 MiB, thread cache 256 KiB, bypass 1 MiB, request context on); hooks.cpp flips the request switch.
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
#include <unistd.h>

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

/* ---- hooks (hooks.cpp) ---- */
void memctx_hook_set_request_enabled (bool on);
bool memctx_hook_request_enabled (void);

static const size_t RESERVE = (size_t) 256 * 1024 * 1024;
static const size_t CACHE_CAP = (size_t) 256 * 1024;
static const size_t BYPASS = (size_t) 1024 * 1024;

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, RESERVE, CACHE_CAP, BYPASS, true, 0 };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  memctx_hook_set_request_enabled (true);
  memctx_Request_max_chunk = BYPASS;
}

/* the thread back to nothing: no bracket, no request context, no cached run */
static void
clean_thread ()
{
  REQUIRE (tl_state.depth == 0);
  memctx_thread_release (&tl_state);
  REQUIRE (tl_state.live_contexts == 0);
  REQUIRE (tl_state.mem_allocated == 0);
  REQUIRE (tl_state.current == nullptr);
  REQUIRE (tl_state.base == nullptr);
  REQUIRE (tl_state.request == nullptr);
}

static const MEMCTX_CHUNK *
header_of (const void *p)
{
  return (const MEMCTX_CHUNK *) ((const char *) p - MEMCTX_CHUNK_HEADER_SIZE);
}

static size_t
freelist_length (const MEMCTX * ctx, int cls)
{
  size_t n = 0;
  /* bounded: a free list a wrong free made circular reads as 1000 */
  for (void *p = ctx->freelist[cls]; p != nullptr && n < 1000; p = *(void **) p)
    {
      n++;
    }
  return n;
}

TEST_CASE ("Q1 a bracket makes the request context the base, its end resets it", "[contract]")
{
  backend ();
  clean_thread ();

  memctx_request_begin (nullptr);
  MEMCTX *req = tl_state.request;
  REQUIRE (req != nullptr);
  CHECK (tl_state.depth == 1);
  CHECK (tl_state.base == req);
  CHECK (tl_state.current == req);
  CHECK ((req->flags & MEMCTX_FLAG_TRACKED) != 0);
  CHECK ((req->flags & MEMCTX_FLAG_REQUEST) != 0);
  CHECK (req->kind == MEMCTX_GENERAL);
  const uint32_t epoch1 = req->epoch;

  /* chunks of every class and a large one, the current epoch in their headers */
  std::vector<void *> ptrs;
  for (int i = 0; i < 400; i++)
    {
      void *p = memctx_alloc (tl_state.current, 16 + (i * 97) % 8000);
      REQUIRE (p != nullptr);
      CHECK (header_of (p)->epoch == epoch1);
      ptrs.push_back (p);
    }
  void *large = memctx_alloc (tl_state.current, 200 * 1024);
  REQUIRE (large != nullptr);
  CHECK (header_of (large)->epoch == epoch1);
  CHECK (memctx_mem_allocated (req, false) > MEMCTX_SLOT_SIZE);
  /* a freed chunk goes to the free list (the owner, the epoch) */
  CHECK (memctx_free_checked (&tl_state, ptrs[0]));

  CHECK (memctx_request_end (nullptr));
  CHECK (tl_state.depth == 0);
  CHECK (tl_state.base == nullptr);
  CHECK (tl_state.current == nullptr);
  CHECK (tl_state.request == req);
  CHECK (req->epoch != epoch1);
  /* only the first block (holding the context) is kept */
  CHECK (memctx_mem_allocated (req, false) == MEMCTX_SLOT_SIZE);
  for (int c = 0; c < MEMCTX_NUM_CLASSES; c++)
    {
      CHECK (req->freelist[c] == nullptr);
    }
  /* the trim ran: nothing pending, the counts flushed */
  CHECK (tl_state.pending_bytes == 0);
  CHECK (tl_state.delta_in_use == 0);

  /* the next bracket takes the same context back */
  memctx_request_begin (nullptr);
  CHECK (tl_state.request == req);
  CHECK (tl_state.current == req);
  CHECK (memctx_request_end (nullptr));
  clean_thread ();
}

TEST_CASE ("Q2 a nested bracket only counts; the outermost end resets", "[contract]")
{
  backend ();
  clean_thread ();

  memctx_request_begin (nullptr);
  MEMCTX *req = tl_state.request;
  REQUIRE (req != nullptr);
  char *outer = (char *) memctx_alloc (tl_state.current, 300);
  REQUIRE (outer != nullptr);
  memset (outer, 0x5a, 300);
  const uint32_t epoch = req->epoch;

  /* SA's method call: EXIT_SERVER_IN_METHOD_CALL drops db_on_server to 0, the method's code enters the server again */
  memctx_request_begin (nullptr);
  CHECK (tl_state.depth == 2);
  CHECK (tl_state.base == req);
  char *inner = (char *) memctx_alloc (tl_state.current, 200);
  REQUIRE (inner != nullptr);
  CHECK (memctx_block_of (inner)->owner == req);
  CHECK_FALSE (memctx_request_end (nullptr));	/* the inner end: no reset */
  CHECK (tl_state.depth == 1);
  CHECK (tl_state.base == req);
  CHECK (tl_state.current == req);
  CHECK (req->epoch == epoch);
  /* the outer request's value is intact and still its context's */
  bool intact = true;
  for (int i = 0; i < 300; i++)
    {
      intact = intact && ((unsigned char) outer[i] == 0x5a);
    }
  CHECK (intact);
  CHECK (memctx_ptr_is_live (&tl_state, outer));
  CHECK (memctx_free_checked (&tl_state, inner));

  CHECK (memctx_request_end (nullptr));	/* the outermost end */
  CHECK (tl_state.depth == 0);
  CHECK (req->epoch != epoch);
  CHECK_FALSE (memctx_ptr_is_live (&tl_state, outer));

#if !defined (NDEBUG)
  /* an end with no begin: reported, the depth stays 0 */
  const int before = g_check_failed;
  CHECK (memctx_request_end (nullptr));
  CHECK (g_check_failed == before + 1);
  CHECK (g_last_check == "a request bracket ended that was not begun");
#endif
  CHECK (tl_state.depth == 0);
  clean_thread ();
}

TEST_CASE ("Q3 a late free and a late realloc do nothing, counted", "[contract]")
{
  backend ();
  clean_thread ();

  memctx_request_begin (nullptr);
  MEMCTX *req = tl_state.request;
  REQUIRE (req != nullptr);
  /* a 4 KiB chunk carved after a run of small ones: the next request carves small ones only, not reaching it */
  for (int i = 0; i < 20; i++)
    {
      REQUIRE (memctx_alloc (tl_state.current, 40) != nullptr);
    }
  void *late = memctx_alloc (tl_state.current, 4000);
  REQUIRE (late != nullptr);
  const int cls = memctx_size_class (4000);
  CHECK (memctx_request_end (nullptr));

  memctx_request_begin (nullptr);
  REQUIRE (memctx_alloc (tl_state.current, 40) != nullptr);	/* carves only the start of the block again */
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed;
  CHECK_FALSE (memctx_free_checked (&tl_state, late));
  CHECK (memctx_foreign_free_count () == refused + 1);
  CHECK (freelist_length (req, cls) == 0);	/* nothing went to the free list */
  CHECK (memctx_realloc_ptr (late, 6000) == nullptr);
  CHECK (memctx_foreign_free_count () == refused + 2);
#if !defined (NDEBUG)
  CHECK (g_check_failed == checks + 2);
#else
  (void) checks;
#endif
  /* the request goes on: an allocation of the late chunk's class is carved fresh */
  void *fresh = memctx_alloc (tl_state.current, 4000);
  REQUIRE (fresh != nullptr);
  CHECK (fresh != late);
  CHECK (memctx_request_end (nullptr));
  clean_thread ();
}

TEST_CASE ("Q3b (the limit) an address carved again in the current epoch is the new chunk's", "[contract]")
{
  backend ();
  clean_thread ();

  memctx_request_begin (nullptr);
  void *old = memctx_alloc (tl_state.current, 100);
  REQUIRE (old != nullptr);
  CHECK (memctx_request_end (nullptr));

  memctx_request_begin (nullptr);
  void *now = memctx_alloc (tl_state.current, 100);	/* the same class at the same place: the old address again */
  REQUIRE (now == old);
  /* a late free of the old pointer reads the new header: indistinguishable, the new chunk is freed */
  CHECK (memctx_free_checked (&tl_state, old));
  CHECK (memctx_request_end (nullptr));
  clean_thread ();
}

TEST_CASE ("Q4 another thread's free and realloc do nothing, counted", "[contract]")
{
  backend ();
  clean_thread ();

  memctx_request_begin (nullptr);
  MEMCTX *req = tl_state.request;
  REQUIRE (req != nullptr);
  void *p = memctx_alloc (tl_state.current, 500);
  void *big = memctx_alloc (tl_state.current, 100 * 1024);
  REQUIRE ((p && big));
  const int cls = memctx_size_class (500);
  const size_t held = memctx_mem_allocated (req, false);
  const uint64_t refused = memctx_foreign_free_count ();

  bool freed_p = true, freed_big = true;
  void *moved = (void *) 1;
  std::thread other ([&] ()
  {
    /* its own (empty) state, as a thread entry of its own would be */
    freed_p = memctx_free_checked (&tl_state, p);
    freed_big = memctx_free_checked (&tl_state, big);
    moved = memctx_realloc_ptr (p, 4000);
    memctx_thread_release (&tl_state);
  });
  other.join ();
  CHECK_FALSE (freed_p);
  CHECK_FALSE (freed_big);
  CHECK (moved == nullptr);
  CHECK (memctx_foreign_free_count () == refused + 3);
  CHECK (freelist_length (req, cls) == 0);
  CHECK (memctx_mem_allocated (req, false) == held);	/* the large chunk's block still the owner's */
  CHECK (memctx_block_of (big)->owner == req);

  /* the owner frees them */
  CHECK (memctx_free_checked (&tl_state, p));
  CHECK (freelist_length (req, cls) == 1);
  CHECK (memctx_free_checked (&tl_state, big));
  CHECK (memctx_mem_allocated (req, false) < held);
  CHECK (memctx_request_end (nullptr));
  clean_thread ();
}

TEST_CASE ("Q4b a free on another thread never reads the owner's MEMCTX", "[contract]")
{
  backend ();
  clean_thread ();

  /* the context's storage in a page of its own, standing for a context on its owner's stack
   * (qexec_execute_query ()'s): this thread makes the page unreadable before it frees */
  const size_t page = (size_t) sysconf (_SC_PAGESIZE);
  REQUIRE (sizeof (MEMCTX) <= page);
  void *mem = mmap (nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE (mem != MAP_FAILED);
  MEMCTX *ctx = (MEMCTX *) mem;

  std::atomic<int> step {0};
  void *p = nullptr, *big = nullptr;
  bool made = false;
  std::thread owner ([&] ()
  {
    made = (memctx_init (ctx, nullptr, "owner", MEMCTX_GENERAL, nullptr) == NO_ERROR);
    if (made)
      {
	p = memctx_alloc (ctx, 500);
	big = memctx_alloc (ctx, 100 * 1024);
      }
    step = 1;
    while (step != 2)
      {
	std::this_thread::yield ();
      }
    if (made)
      {
	memctx_delete (ctx);
      }
    memctx_thread_release (&tl_state);
  });
  while (step != 1)
    {
      std::this_thread::yield ();
    }
  const bool ready = made && p != nullptr && big != nullptr;
  if (ready)
    {
      REQUIRE (mprotect (mem, page, PROT_NONE) == 0);
      const uint64_t refused = memctx_foreign_free_count ();
      CHECK_FALSE (memctx_ptr_is_live (&tl_state, p));
      CHECK_FALSE (memctx_ptr_is_live (&tl_state, big));
      CHECK_FALSE (memctx_free_checked (&tl_state, p));
      CHECK_FALSE (memctx_free_checked (&tl_state, big));
      CHECK (memctx_realloc_ptr (p, 4000) == nullptr);
      CHECK (memctx_foreign_free_count () == refused + 3);
      /* what the header tells another thread: the owner's thread state, by value */
      CHECK (memctx_block_thread (memctx_block_of (p)) != nullptr);
      CHECK (memctx_block_thread (memctx_block_of (p)) != &tl_state);
      REQUIRE (mprotect (mem, page, PROT_READ | PROT_WRITE) == 0);
    }
  step = 2;
  owner.join ();
  CHECK (ready);
  munmap (mem, page);
  clean_thread ();
}

TEST_CASE ("Q5 memctx_request_context=no keeps the private heap", "[contract]")
{
  backend ();
  clean_thread ();
  memctx_hook_set_request_enabled (false);

  memctx_request_begin (nullptr);
  CHECK (tl_state.depth == 1);
  CHECK (tl_state.base == nullptr);
  CHECK (tl_state.current == nullptr);
  CHECK (tl_state.request == nullptr);
  memctx_request_begin (nullptr);
  CHECK (tl_state.depth == 2);
  CHECK_FALSE (memctx_request_end (nullptr));
  CHECK (memctx_request_end (nullptr));
  CHECK (tl_state.depth == 0);
  CHECK (tl_state.live_contexts == 0);

  memctx_hook_set_request_enabled (true);
  clean_thread ();
}

TEST_CASE ("Q6 a retired entry gives its request context and its runs back", "[contract]")
{
  backend ();
  clean_thread ();
  const size_t cached_before = memctx_server_mem_cached ();

  /* a request that took many blocks: the kept cache fills, the rest goes back at the end (trim) */
  memctx_request_begin (nullptr);
  for (int i = 0; i < 40; i++)
    {
      REQUIRE (memctx_alloc (tl_state.current, 30 * 1024) != nullptr);
    }
  CHECK (memctx_request_end (nullptr));
  CHECK (tl_state.request != nullptr);
  CHECK (tl_state.cached_bytes > 0);
  CHECK (tl_state.cached_bytes <= CACHE_CAP);
  CHECK (tl_state.pending_bytes == 0);
  CHECK (tl_state.live_contexts == 1);

  memctx_thread_release (&tl_state);
  CHECK (tl_state.request == nullptr);
  CHECK (tl_state.cached_bytes == 0);
  CHECK (tl_state.pending_bytes == 0);
  CHECK (tl_state.mem_allocated == 0);
  CHECK (tl_state.live_contexts == 0);
  CHECK (tl_state.delta_in_use == 0);
  CHECK (tl_state.delta_cached == 0);
  CHECK (memctx_server_mem_cached () == cached_before);
  for (int k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      for (int b = 0; b < MEMCTX_CACHE_MAX_RUN; b++)
	{
	  CHECK (tl_state.cache[k][b] == nullptr);
	}
    }

  /* the next bracket makes a new request context */
  memctx_request_begin (nullptr);
  CHECK (tl_state.request != nullptr);
  CHECK (memctx_request_end (nullptr));
  clean_thread ();
}

TEST_CASE ("Q7 memctx_request_max_chunk bounds the request context only", "[contract]")
{
  backend ();
  clean_thread ();
  memctx_Request_max_chunk = (size_t) 64 * 1024;

  memctx_request_begin (nullptr);
  MEMCTX *other = memctx_create (nullptr, "other", MEMCTX_GENERAL, nullptr);
  REQUIRE (other != nullptr);
  CHECK (memctx_alloc (tl_state.current, 100 * 1024) == nullptr);	/* the private heap's */
  CHECK (memctx_alloc (tl_state.current, 64 * 1024) != nullptr);
  CHECK (memctx_alloc (tl_state.current, MEMCTX_MAX_SMALL) != nullptr);	/* a size class */
  void *o = memctx_alloc (other, 100 * 1024);
  CHECK (o != nullptr);
  memctx_delete (other);
  CHECK (memctx_request_end (nullptr));

  memctx_Request_max_chunk = BYPASS;
  clean_thread ();
}

TEST_CASE ("Q8 a lazy context is set up at its first use", "[contract]")
{
  backend ();
  clean_thread ();
  const int live = tl_state.live_contexts;

  MEMCTX lazy;
  REQUIRE (memctx_init_lazy (&lazy, "exec", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  CHECK (lazy.serial == 0);
  CHECK (lazy.first_child == nullptr);
  CHECK (lazy.blocks == nullptr);
  CHECK (memctx_mem_allocated (&lazy, true) == 0);
  CHECK (tl_state.live_contexts == live);
  tl_state.query = &lazy;
  memctx_delete (&lazy);
  CHECK (tl_state.query == nullptr);
  CHECK (tl_state.live_contexts == live);
  CHECK (tl_state.mem_allocated == 0);

  /* a child under it */
  MEMCTX lazy2;
  REQUIRE (memctx_init_lazy (&lazy2, "exec", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  MEMCTX *child = memctx_create (&lazy2, "scan", MEMCTX_ROW, nullptr);
  REQUIRE (child != nullptr);
  CHECK (lazy2.serial != 0);
  CHECK (child->parent == &lazy2);
  CHECK (tl_state.live_contexts == live + 2);
  memctx_delete (&lazy2);
  CHECK (tl_state.live_contexts == live);

  /* an allocation from it (the fast path finds no room and no free chunk) */
  MEMCTX lazy3;
  REQUIRE (memctx_init_lazy (&lazy3, "exec", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  void *p = memctx_alloc (&lazy3, 64);
  REQUIRE (p != nullptr);
  CHECK (memctx_block_of (p)->owner == &lazy3);
  CHECK (lazy3.serial != 0);
  CHECK (tl_state.live_contexts == live + 1);
  memctx_delete (&lazy3);
  CHECK (tl_state.live_contexts == live);
  memctx_thread_trim (&tl_state);
  clean_thread ();
}

TEST_CASE ("Q9 the reservation and L from the conf", "[contract]")
{
  const uint64_t GB = (uint64_t) 1024 * 1024 * 1024;
  const uint64_t MB = (uint64_t) 1024 * 1024;
  const uint64_t TB = 1024 * GB;

  /* the base: the cgroup's limit when lower than RAM, less both buffers */
  CHECK (memctx_memory_base (256 * GB, 64 * GB, 16 * GB, 1 * GB) == 47 * GB);
  CHECK (memctx_memory_base (64 * GB, 0, 16 * GB, 256 * MB) == 48 * GB - 256 * MB);
  CHECK (memctx_memory_base (64 * GB, 256 * GB, 16 * GB, 0) == 48 * GB);	/* a cgroup above RAM: RAM */
  CHECK (memctx_memory_base (0, 32 * GB, 0, 0) == 32 * GB);	/* RAM unknown */
  /* the buffers take it all: 0 */
  CHECK (memctx_memory_base (8 * GB, 0, 16 * GB, 0) == 0);
  CHECK (memctx_memory_base (8 * GB, 0, 7 * GB, 2 * GB) == 0);

  /* the reservation: the base, floored at 1 GB, capped at 1 TB, rounded up to 4 MiB */
  CHECK (memctx_reserve_compute (47 * GB, 0, 0) == 47 * GB);
  CHECK (memctx_reserve_compute (0, 0, 0) == 1 * GB);	/* data buffer above the base: the floor */
  CHECK (memctx_reserve_compute (300 * MB, 0, 0) == 1 * GB);
  CHECK (memctx_reserve_compute (4 * TB, 0, 0) == 1 * TB);
  CHECK (memctx_reserve_compute (10 * GB + 1, 0, 0) == 10 * GB + 4 * MB);
  /* an explicit L: twice it when larger than the base */
  CHECK (memctx_reserve_compute (10 * GB, 8 * GB, 0) == 16 * GB);
  CHECK (memctx_reserve_compute (40 * GB, 8 * GB, 0) == 40 * GB);
  CHECK (memctx_reserve_compute (10 * GB, 900 * GB, 0) == 1 * TB);
  CHECK (memctx_reserve_compute (10 * GB, 64 * TB, 0) == 1 * TB);
  /* an explicit reserve overrides, as it is */
  CHECK (memctx_reserve_compute (47 * GB, 8 * GB, 64 * MB) == 64 * MB);
  CHECK (memctx_reserve_compute (0, 0, 2 * TB) == 2 * TB);

  /* the automatic L: half of the same base, 1 GB at least */
  CHECK (memctx_work_mem_limit_compute (47 * GB) == 47 * GB / 2);
  CHECK (memctx_work_mem_limit_compute (1 * GB) == 1 * GB);
  CHECK (memctx_work_mem_limit_compute (0) == 1 * GB);
}

#if !defined (NDEBUG)
TEST_CASE ("D2 debug: live chunks counted, misuse reported", "[contract]")
{
  backend ();
  clean_thread ();

  memctx_request_begin (nullptr);
  MEMCTX *req = tl_state.request;
  REQUIRE (req != nullptr);
  void *a = memctx_alloc (tl_state.current, 10);
  void *b = memctx_alloc (tl_state.current, 9000);
  REQUIRE ((a && b));
  CHECK (req->debug_live == 2);
  CHECK (memctx_free_checked (&tl_state, a));
  CHECK (req->debug_live == 1);

  /* a window left switched at the end */
  MEMCTX *row = memctx_create (req, "row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  (void) memctx_thread_switch (&tl_state, row);
  const int before = g_check_failed;
  CHECK (memctx_request_end (nullptr));
  CHECK (g_check_failed == before + 1);
  CHECK (g_last_check == "a window left switched at the end of a request");
  CHECK (tl_state.current == nullptr);
  CHECK (req->debug_live == 0);
  clean_thread ();
}
#endif
