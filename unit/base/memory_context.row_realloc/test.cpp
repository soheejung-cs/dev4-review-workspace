/*
 * CBRD-28848 phase 1 -- a row value grown by realloc in small steps keeps one copy, and a realloc the context cannot
 * serve moves to the private heap (src/base/memory_context.c memctx_realloc_ptr / memctx_free_moved, through
 * src/base/memory_alloc.c db_private_realloc, SA_MODE).
 *
 * Found by the adversarial difftest (claude-workspace projects/CBRD-28848/repro/difftest-20261212,
 * narrow/replace_rowctx_blowup.sql): `LENGTH (REPLACE (LPAD (v, 200000, 'ab'), 'a', 'cc'))` in a data filter grows
 * qstr_replace ()'s match array by 256 bytes per 32 matches (string_opfunc.c REPL_POS_ARRAY_EXTENT) with
 * db_private_realloc () inside the row window.  Above 16 KiB a row value takes a run of its own; every realloc took a
 * new run and copied, and the old runs stayed until the next row's reset -- O(n^2) memory (SA peak RSS 1,425 MB
 * against 205 MB), and with a 64 MiB address range the realloc failed with "out of virtual memory".
 *
 *   Q1  [contract] the repro's array: 256 bytes, then +256 per step up to 800,000 bytes (100,000 matches), in a row
 *       window, for 3 rows: never NULL, every position written stays, the row context holds at most twice the final
 *       size (plus its first blocks), and the thread keeps no more than its cap; a REPLACE-sized result after it
 *   Q2  [contract] the same past memctx_bypass_size (1,600,000 bytes, 400,000 characters): the value moves to the
 *       private heap once, its last block goes back, the rest grows on the heap
 *   Q3  [contract] a value alone in its block (above 16 KiB): a realloc that still fits keeps the pointer
 *       (growing or shrinking); one that does not moves it
 *       and gives the old block back at once (the context's bytes drop), while a stray late free of the old pointer
 *       still does nothing (its page says ROW whatever became of the block)
 *   Q4  [contract] the system gives no more segments: a realloc the context cannot serve (row value in the window,
 *       GENERAL chunk outside it) moves the value to the private heap with its bytes, no error, the context's copy
 *       let go
 *
 * Real code: memory_context.c (unit under test), memory_alloc.c (SA db_private_*).  Faked: the lea heap
 * (hl_lea_alloc/realloc/free over malloc, counting live blocks), db_is_utility_thread () (false), db_on_server (1),
 * er_set () (records the error), memctx_check_failed () (counts), memctx_debug_log_bypass () (no log),
 * memctx_log_refusal () (no log), memctx_os_map () (the system's mmap, aligned to 1 MiB as the real one, or NULL
 * while a case has the system refuse).  Thread cache 1 MiB, bypass 1 MiB (the defaults).  Q1 prints `ROWGROW ...`
 * with the context's bytes and what the pool has handed out.
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "memory_alloc.h"
#include "memory_context.h"
#include "error_code.h"

#include <cstdio>
#include <sys/mman.h>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

/* ---- fakes ---- */
bool
db_is_utility_thread ()
{
  return false;
}

unsigned int db_on_server = 1;

static int g_errid = 0;

extern "C" void
er_set (int, const char *, const int, int err_id, int, ...)
{
  g_errid = err_id;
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

/* the range's refusals go to the error log in every build: not here */
void
memctx_log_refusal (INT64, uint32_t, int)
{
}

static std::set<void *> g_live;	/* blocks of the private heap not freed yet */

void *
hl_lea_alloc (UINTPTR, size_t sz)
{
  void *p = malloc (sz);
  if (p != nullptr)
    {
      g_live.insert (p);
    }
  return p;
}

void *
hl_lea_realloc (UINTPTR, void *ptr, size_t sz)
{
  if (ptr != nullptr)
    {
      g_live.erase (ptr);
    }
  void *p = realloc (ptr, sz);
  if (p != nullptr)
    {
      g_live.insert (p);
    }
  return p;
}

void
hl_lea_free (UINTPTR, void *ptr)
{
  if (ptr != nullptr && g_live.erase (ptr) == 1)
    {
      free (ptr);
    }
}

/* the system's answer to a request for a segment: NULL while a case has it refuse */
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

static void
setup ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 1 << 20, (size_t) 1 << 20 };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  private_heap_id = 1;
  REQUIRE (memctx_Sa_thread.current == nullptr);
}

/* what the pool has handed out (to contexts and to the thread's cache), in kB */
static long
range_rss_kb ()
{
  MEMCTX_POOL_STATS st;
  memctx_pool_stats (&st);
  return (long) ((st.mapped_bytes - st.free_bytes) >> 10);
}

/* the header of the block a live pointer of this thread lies in */
static MEMCTX_BLOCK *
block_of (const void *p)
{
  MEMCTX_UNIT *unit = memctx_unit_of (p);
  const int page = memctx_unit_page (unit, p);
  MEMCTX_HEAD *head = memctx_unit_head (unit, p, page);
  return (MEMCTX_BLOCK *) (unit->base + ((uintptr_t) (head - unit->head) << (MEMCTX_PAGE_SHIFT + 1)));
}

/* qstr_replace ()'s match array: 2 ints per match, 32 matches more per realloc */
static int *
grow_positions (int matches, bool *ok, size_t *peak_ctx)
{
  int size = 32;
  int *arr = (int *) db_private_alloc (NULL, 2 * sizeof (int) * size);
  *ok = (arr != nullptr);
  for (int i = 0; *ok && i < matches; i++)
    {
      if (i >= size)
	{
	  size += 32;
	  arr = (int *) db_private_realloc (NULL, arr, 2 * sizeof (int) * size);
	  if (arr == nullptr)
	    {
	      *ok = false;
	      break;
	    }
	}
      arr[i * 2] = i * 3;
      arr[i * 2 + 1] = 1;
      if (peak_ctx != nullptr && memctx_Sa_thread.current != nullptr)
	{
	  size_t now = memctx_mem_allocated (memctx_Sa_thread.current, false);
	  *peak_ctx = (now > *peak_ctx) ? now : *peak_ctx;
	}
    }
  return arr;
}

static bool
positions_intact (const int *arr, int matches)
{
  for (int i = 0; i < matches; i++)
    {
      if (arr[i * 2] != i * 3 || arr[i * 2 + 1] != 1)
	{
	  return false;
	}
    }
  return true;
}

TEST_CASE ("Q1 a row value grown by small steps keeps one copy", "[contract]")
{
  setup ();
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  const int matches = 100000;
  const size_t final_bytes = 2 * sizeof (int) * (size_t) matches;
  g_errid = 0;
  for (int r = 0; r < 3; r++)
    {
      memctx_reset (row);
      MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);
      bool ok = false;
      size_t peak = 0;
      int *arr = grow_positions (matches, &ok, &peak);
      CHECK (ok);
      if (ok)
	{
	  CHECK (memctx_owns_ptr (arr));
	  CHECK (positions_intact (arr, matches));
	  void *result = db_private_alloc (NULL, 300001);	/* REPLACE's result */
	  CHECK (result != nullptr);
	  db_private_free (NULL, arr);
	}
      printf ("ROWGROW row=%d final=%zu peak_ctx=%zu ctx_now=%zu cached=%zu pool_out_kb=%ld errid=%d\n",
	      r, final_bytes, peak, memctx_mem_allocated (row, false), memctx_Sa_thread.cached_bytes, range_rss_kb (),
	      g_errid);
      fflush (stdout);
      CHECK (peak <= 2 * final_bytes + (size_t) 64 * 1024);
      CHECK (memctx_Sa_thread.cached_bytes <= (size_t) 1 << 20);
      (void) memctx_thread_switch (&memctx_Sa_thread, saved);
    }
  CHECK (g_errid == 0);
  CHECK (g_check_failed == 0);
  memctx_delete (row);
  memctx_thread_trim (&memctx_Sa_thread);
}

TEST_CASE ("Q2 past the threshold the value moves to the private heap once", "[contract]")
{
  setup ();
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  const size_t live0 = g_live.size ();
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);
  const int matches = 200000;	/* 1,600,000 bytes */
  bool ok = false;
  size_t peak = 0;
  int *arr = grow_positions (matches, &ok, &peak);
  if (!ok)
    {
      (void) memctx_thread_switch (&memctx_Sa_thread, saved);
      FAIL ("the growth failed");
    }
  printf ("ROWGROW2 final=%d peak_ctx=%zu ctx_now=%zu cached=%zu pool_out_kb=%ld errid=%d\n",
	  2 * (int) sizeof (int) * matches, peak, memctx_mem_allocated (row, false), memctx_Sa_thread.cached_bytes,
	  range_rss_kb (), g_errid);
  fflush (stdout);
  CHECK_FALSE (memctx_owns_ptr (arr));
  CHECK (g_live.size () == live0 + 1);
  CHECK (positions_intact (arr, matches));
  CHECK (peak <= (size_t) 2 << 20);
  /* the block it left went back: only the row's first blocks (8, 16 and 32 KiB) stay */
  CHECK (memctx_mem_allocated (row, false) <= (size_t) 64 * 1024);
  db_private_free (NULL, arr);
  CHECK (g_live.size () == live0);
  (void) memctx_thread_switch (&memctx_Sa_thread, saved);
  memctx_delete (row);
  memctx_thread_trim (&memctx_Sa_thread);
}

TEST_CASE ("Q3 a value alone in its block: grows in place, or moves and gives the block back", "[contract]")
{
  setup ();
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);
  (void) db_private_alloc (NULL, 100);	/* the first block, kept by the resets */
  const size_t base = memctx_mem_allocated (row, false);
  /* above what a row bumps: a block of its own, 128 KiB (131,008 bytes after its header) */
  char *v = (char *) db_private_alloc (NULL, 70000);
  bool alone = (v != nullptr && block_of (v)->large == 1);
  CHECK (alone);
  if (alone)
    {
      memset (v, 'x', 70000);
      CHECK (memctx_mem_allocated (row, false) == base + MEMCTX_ORDER_BYTES (5));
      char *w = (char *) db_private_realloc (NULL, v, 120000);	/* still fits the block */
      CHECK (w == v);
      memset (w + 70000, 'y', 50000);
      char *s = (char *) db_private_realloc (NULL, w, 100000);	/* shrinking: in place */
      CHECK (s == v);
      char *m = (char *) db_private_realloc (NULL, s, 140000);	/* 256 KiB: a new block */
      CHECK (m != nullptr);
      if (m != nullptr)
	{
	  CHECK (m != v);
	  CHECK ((m[0] == 'x' && m[69999] == 'x' && m[70000] == 'y' && m[99999] == 'y'));
	  /* the old block went back at once: the context holds its first block and the new one only */
	  CHECK (memctx_mem_allocated (row, false) == base + MEMCTX_ORDER_BYTES (6));
	  /* told by its page: still a ROW segment's, and no context of the thread holds it */
	  CHECK (memctx_is_row_ptr (v));
	  CHECK_FALSE (memctx_ptr_is_live (&memctx_Sa_thread, v));
	  const int before = g_check_failed;
	  db_private_free (NULL, v);	/* a stray late free of the moved pointer */
	  CHECK (g_check_failed == before);
	}
    }
  (void) memctx_thread_switch (&memctx_Sa_thread, saved);
  memctx_delete (row);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}

TEST_CASE ("Q4 a realloc the context cannot serve (no segment left) moves to the private heap", "[contract]")
{
  setup ();
  g_errid = 0;
  /* the earlier cases' blocks the thread keeps go back to the pool, where the loops below use them up */
  memctx_thread_final (&memctx_Sa_thread);
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  MEMCTX *gen = memctx_create (nullptr, "gen", MEMCTX_GENERAL, nullptr);
  REQUIRE ((row && gen));
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);
  (void) db_private_alloc (NULL, 100);
  char *v = (char *) db_private_alloc (NULL, 70000);	/* a block of its own, 128 KiB */
  (void) memctx_thread_switch (&memctx_Sa_thread, saved);
  REQUIRE (v != nullptr);
  REQUIRE (memctx_owns_ptr (v));
  REQUIRE (block_of (v)->large == 1);
  memset (v, 'r', 70000);
  char *g = (char *) memctx_alloc (gen, 30000);	/* a GENERAL large chunk */
  REQUIRE (g != nullptr);
  memset (g, 'g', 30000);

  /* the system gives no more segments, and the pool is used up: no GENERAL block of 32 KiB or more, no ROW block of
   * 128 KiB or more (taking them until none is left splits every larger one) */
  g_refuse_segments = true;
  std::vector<void *> fill;
  for (;;)
    {
      void *c = memctx_alloc (gen, 20000);
      if (c == nullptr)
	{
	  break;
	}
      fill.push_back (c);
    }
  for (;;)
    {
      void *c = memctx_alloc (row, 100000);
      if (c == nullptr)
	{
	  break;
	}
    }
  const size_t live0 = g_live.size ();

  saved = memctx_thread_switch (&memctx_Sa_thread, row);
  const size_t row_before = memctx_mem_allocated (row, false);
  char *v2 = (char *) db_private_realloc (NULL, v, 200000);
  (void) memctx_thread_switch (&memctx_Sa_thread, saved);
  REQUIRE (v2 != nullptr);	/* the old code: NULL, "out of virtual memory" */
  CHECK_FALSE (memctx_owns_ptr (v2));
  CHECK ((v2[0] == 'r' && v2[69999] == 'r'));
  CHECK (memctx_mem_allocated (row, false) == row_before - MEMCTX_ORDER_BYTES (5));	/* its block went back */

  char *g2 = (char *) db_private_realloc (NULL, g, 100000);
  REQUIRE (g2 != nullptr);
  CHECK_FALSE (memctx_owns_ptr (g2));
  CHECK ((g2[0] == 'g' && g2[29999] == 'g'));
  CHECK (g_live.size () == live0 + 2);
  CHECK (g_errid == 0);
  CHECK (g_check_failed == 0);

  g_refuse_segments = false;
  db_private_free (NULL, v2);
  db_private_free (NULL, g2);
  CHECK (g_live.size () == live0);
  for (void *c : fill)
    {
      memctx_free (c);
    }
  memctx_delete (gen);
  memctx_delete (row);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
}
