/*
 * CBRD-28848 phase 1 -- the threshold between contexts and the private heap, through db_private_alloc/free/realloc
 * (src/base/memory_alloc.c, SA_MODE) with real contexts (src/base/memory_context.c) and the real lea heap.
 *
 * Inside a switched window (memctx_switch (), as eval_data_filter () opens one) db_private_alloc () asks the current
 * context first.  A request above memctx_bypass_size (1 MiB by default) is not a context's: the context refuses it and
 * the private heap serves it exactly as before contexts existed, with its PRIVATE_MALLOC_HEADER; db_private_free ()
 * routes each pointer by its address; db_private_realloc () keeps a context value in its context while it fits and
 * moves it to the private heap once it grows past the threshold.
 *
 *   R1  [contract] in a window: up to the threshold from the context, above it from the private heap (counted by the
 *       context in a debug build); db_private_free () gives each back where it came from
 *   R2  [contract] realloc of a context value: in its context up to the threshold, moved to the private heap past it
 *       (bytes kept, the context chunk freed); a heap value grows on the heap
 *   R3  [contract] outside a window everything takes the private heap, whatever the size
 *
 * Real code: memory_context.c (unit under test, SA: one process-wide thread state), memory_alloc.c, lea_heap.c
 * (+ malloc_2_8_3.c).  Faked: db_is_utility_thread () (false), db_on_server (1: the server side of SA),
 * memctx_check_failed () (counts), memctx_debug_log_bypass () (no log), prm_Def (use_system_malloc no, which a debug
 * build's hl_register_lea_heap () reads).  The backend is set up once: thread
 * cache 256 KiB, bypass 1 MiB (the default).
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "memory_alloc.h"
#include "memory_context.h"
#include "error_code.h"
#include "system_parameter.h"

#include <cstdint>
#include <cstring>
#include <string>

/* ---- fakes ---- */
bool
db_is_utility_thread ()
{
  return false;
}

unsigned int db_on_server = 1;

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

/* a debug build's hl_register_lea_heap () asks use_system_malloc (no: a real lea heap) */
SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };
static bool
boot_params ()
{
  prm_Def[PRM_ID_USE_SYSTEM_MALLOC].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_USE_SYSTEM_MALLOC].value.v.b = false;
  return true;
}
static const bool params_booted = boot_params ();

static const size_t BYPASS = (size_t) 1024 * 1024;

static void
setup ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 256 << 10, BYPASS };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  if (private_heap_id == 0)
    {
      private_heap_id = hl_register_lea_heap ();
    }
  REQUIRE (private_heap_id != 0);
  REQUIRE (memctx_Sa_thread.current == nullptr);
}

/* the context that holds a pointer on this thread, NULL when none does (told from the page map and the block's head) */
static MEMCTX *
owner_of (const void *p)
{
  return memctx_ptr_context (&memctx_Sa_thread, p);
}

static bool
filled (const void *p, int c, size_t n)
{
  const unsigned char *b = (const unsigned char *) p;
  for (size_t i = 0; i < n; i++)
    {
      if (b[i] != (unsigned char) c)
	{
	  return false;
	}
    }
  return true;
}

TEST_CASE ("R1 the threshold splits a window's requests between the context and the private heap", "[contract]")
{
  setup ();
  MEMCTX *g = memctx_create (nullptr, "window", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, g);
  const uint64_t bypassed = memctx_debug_bypass_count ();
  const size_t held = memctx_mem_allocated (g, false);

  void *small = db_private_alloc (NULL, 100);
  void *at = db_private_alloc (NULL, BYPASS);
  void *above = db_private_alloc (NULL, BYPASS + 1);
  void *huge = db_private_alloc (NULL, (size_t) 8 << 20);
  REQUIRE ((small && at && above && huge));

  CHECK (memctx_owns_ptr (small));
  CHECK (owner_of (small) == g);
  CHECK (memctx_owns_ptr (at));
  CHECK (owner_of (at) == g);
  /* 1 MiB and its headers are past the largest block: a segment of its own */
  CHECK ((memctx_ptr_page (at) & MEMCTX_PAGE_ORDER_MASK) == MEMCTX_ORDER_DEDICATED);
  /* refused by the context: the private heap's, nothing taken from the context */
  CHECK_FALSE (memctx_owns_ptr (above));
  CHECK_FALSE (memctx_owns_ptr (huge));
  /* small fits the context's self-hosted first block; at takes just the pages it needs: 1 MiB and one for its headers */
  CHECK (memctx_mem_allocated (g, false) == held + BYPASS + MEMCTX_PAGE_SIZE);
#if !defined (NDEBUG)
  CHECK (memctx_debug_bypass_count () == bypassed + 2);
#else
  (void) bypassed;
#endif
  memset (above, 0x11, BYPASS + 1);
  memset (huge, 0x22, (size_t) 8 << 20);
  CHECK (filled (above, 0x11, BYPASS + 1));

  /* each goes back where it came from: the heap pointers to lea (a context free of them would abort or corrupt) */
  db_private_free (NULL, above);
  db_private_free (NULL, huge);
  db_private_free (NULL, at);
  CHECK (memctx_mem_allocated (g, false) == held);
  db_private_free (NULL, small);
  CHECK (g_check_failed == 0);

  CHECK (memctx_thread_switch (&memctx_Sa_thread, saved) == g);
  memctx_delete (g);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}

TEST_CASE ("R2 realloc keeps a value in its context up to the threshold, moves it past", "[contract]")
{
  setup ();
  MEMCTX *g = memctx_create (nullptr, "window", MEMCTX_GENERAL, nullptr);
  REQUIRE (g != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, g);

  char *v = (char *) db_private_alloc (NULL, 1000);
  REQUIRE (v != nullptr);
  REQUIRE (memctx_owns_ptr (v));
  memset (v, 0x33, 1000);
  /* grows within the context: a large chunk of 200 KiB, then the threshold itself */
  char *w = (char *) db_private_realloc (NULL, v, (size_t) 200 << 10);
  REQUIRE (w != nullptr);
  CHECK (memctx_owns_ptr (w));
  CHECK (filled (w, 0x33, 1000));
  memset (w, 0x44, (size_t) 200 << 10);
  char *x = (char *) db_private_realloc (NULL, w, BYPASS);
  REQUIRE (x != nullptr);
  CHECK (memctx_owns_ptr (x));
  CHECK (owner_of (x) == g);
  CHECK (filled (x, 0x44, (size_t) 200 << 10));
  memset (x, 0x55, BYPASS);
  const size_t with_x = memctx_mem_allocated (g, false);

  /* past the threshold: moved to the private heap, every byte kept, the context's run released */
  char *y = (char *) db_private_realloc (NULL, x, BYPASS + 4096);
  REQUIRE (y != nullptr);
  CHECK_FALSE (memctx_owns_ptr (y));
  CHECK (filled (y, 0x55, BYPASS));
  CHECK (owner_of (x) == nullptr);
  CHECK (memctx_mem_allocated (g, false) == with_x - (BYPASS + MEMCTX_PAGE_SIZE));
  /* the heap value grows and shrinks on the heap, the window open or not */
  memset (y + BYPASS, 0x66, 4096);
  char *z = (char *) db_private_realloc (NULL, y, (size_t) 6 << 20);
  REQUIRE (z != nullptr);
  CHECK_FALSE (memctx_owns_ptr (z));
  CHECK (filled (z, 0x55, BYPASS));
  CHECK (filled (z + BYPASS, 0x66, 4096));
  char *s = (char *) db_private_realloc (NULL, z, 100);
  REQUIRE (s != nullptr);
  CHECK_FALSE (memctx_owns_ptr (s));
  CHECK (filled (s, 0x55, 100));
  db_private_free (NULL, s);
  CHECK (g_check_failed == 0);

  CHECK (memctx_thread_switch (&memctx_Sa_thread, saved) == g);
  memctx_delete (g);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}

TEST_CASE ("R3 outside a window everything takes the private heap", "[contract]")
{
  setup ();
  void *a = db_private_alloc (NULL, 100);
  void *b = db_private_alloc (NULL, BYPASS);
  void *c = db_private_alloc (NULL, BYPASS + 1);
  REQUIRE ((a && b && c));
  CHECK_FALSE (memctx_owns_ptr (a));
  CHECK_FALSE (memctx_owns_ptr (b));
  CHECK_FALSE (memctx_owns_ptr (c));
  db_private_free (NULL, a);
  db_private_free (NULL, b);
  db_private_free (NULL, c);
  CHECK (memctx_Sa_thread.mem_allocated == 0);
}
