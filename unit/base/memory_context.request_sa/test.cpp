/*
 * CBRD-28848 phase 3 -- the request bracket through db_private_alloc/free/realloc and db_clear_private_heap ()
 * (src/base/memory_alloc.c, SA_MODE) with real contexts (src/base/memory_context.c) and the real lea heap.
 *
 * SA's request is the outermost enter_server () .. exit_server () (network_interface_cl.c): the first opens a bracket
 * when db_on_server becomes 1, the second closes it through db_clear_private_heap () when db_on_server leaves 1.  A
 * method call (query_method.cpp EXIT_SERVER_IN_METHOD_CALL) sets db_on_server to 0 and private_heap_id to 0 in the
 * middle of a request; the server calls of the method's code then enter again (a new private heap) as a nested
 * bracket, which must not reset the outer request.  The cases replay those functions' steps on the real allocator.
 *
 *   S1  [contract] in a bracket db_private_alloc () takes the request context up to memctx_bypass_size, the private
 *       heap above it (PRIVATE_MALLOC_HEADER), and marks the heap dirty; db_clear_private_heap () resets the context
 *       and clears the heap only if it is dirty
 *   S2  [contract] the method call: the inner enter/exit is a nested bracket -- its allocations take the outer request
 *       context, its exit clears only its own heap, the outer request's values stay live and intact until the outer
 *       exit resets them
 *   S3  [contract] after the request: db_private_free () of its pointer does nothing (counted), db_private_realloc ()
 *       refuses it (NULL, ER_OUT_OF_VIRTUAL_MEMORY, counted)
 *   S4  [contract] memctx_request_context=no: the bracket takes the private heap, as before
 *   S5  [contract] a switched window (a cache's context): db_private_alloc () takes the window's context; a request
 *       value resized while the window is current stays in the request context, and one grown past
 *       memctx_bypass_size moves to the private heap -- neither ends up in the window
 *
 * Real code: memory_context.c (unit under test, SA: one process-wide thread state), memory_alloc.c, lea_heap.c
 * (+ malloc_2_8_3.c).  Faked: db_is_utility_thread () (false), db_on_server, memctx_check_failed () (counts),
 * memctx_debug_log_bypass () (no log), prm_Def (use_system_malloc no, er_log_debug no), er_set ()/er_errid ()/er_clear ()
 * (the last error id).  The backend is set up once: thread
 * cache 256 KiB, bypass 1 MiB, request context on; hooks.cpp flips the request switch.
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "error_manager.h"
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

unsigned int db_on_server = 0;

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

/* a debug build's hl_register_lea_heap () asks use_system_malloc (no), er_log_debug () asks er_log_debug (no) */
SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };
static bool
boot_params ()
{
  prm_Def[PRM_ID_USE_SYSTEM_MALLOC].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_USE_SYSTEM_MALLOC].value.v.b = false;
  prm_Def[PRM_ID_ER_LOG_DEBUG].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_ER_LOG_DEBUG].value.v.b = false;
  return true;
}

/* the error a refused realloc sets */
static int g_errid = 0;

void
er_set (int, const char *, const int, int err_id, int, ...)
{
  g_errid = err_id;
}

int
er_errid (void)
{
  return g_errid;
}

void
er_clear (void)
{
  g_errid = 0;
}
static const bool params_booted = boot_params ();

/* ---- hooks (hooks.cpp) ---- */
void memctx_hook_set_request_enabled (bool on);

static const size_t BYPASS = (size_t) 1024 * 1024;

static void
setup ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 256 << 10, BYPASS, true };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  memctx_hook_set_request_enabled (true);
  REQUIRE (memctx_Sa_thread.depth == 0);
  REQUIRE (memctx_Sa_thread.current == nullptr);
}

/* network_interface_cl.c enter_server_no_thread_entry () / exit_server_no_thread_entry (), their memory steps */
static void
enter_server ()
{
  db_on_server++;
  if (private_heap_id == 0)
    {
      private_heap_id = db_create_private_heap ();
    }
  if (db_on_server == 1)
    {
      memctx_request_begin (NULL);
    }
}

static void
exit_server ()
{
  if ((db_on_server - 1) == 0)
    {
      db_clear_private_heap (NULL, private_heap_id);
    }
  db_on_server--;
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

TEST_CASE ("S1 a bracket takes the request context, its end resets it and clears a dirty heap", "[contract]")
{
  setup ();
  enter_server ();
  MEMCTX *req = memctx_Sa_thread.request;
  REQUIRE (req != nullptr);
  REQUIRE (memctx_Sa_thread.current == req);
  memctx_Sa_thread.lea_dirty = false;

  void *small = db_private_alloc (NULL, 100);
  void *at = db_private_alloc (NULL, BYPASS);
  REQUIRE ((small && at));
  CHECK (memctx_ptr_context (&memctx_Sa_thread, small) == req);
  CHECK (memctx_ptr_context (&memctx_Sa_thread, at) == req);
  CHECK_FALSE (memctx_Sa_thread.lea_dirty);
  void *above = db_private_alloc (NULL, BYPASS + 1);
  REQUIRE (above != nullptr);
  CHECK_FALSE (memctx_owns_ptr (above));
  CHECK ((private_user2hl_ptr (above))->magic == PRIVATE_MALLOC_HEADER_MAGIC);
  CHECK (memctx_Sa_thread.lea_dirty);
  db_private_free (NULL, above);
  db_private_free (NULL, small);

  const uint32_t epoch = req->epoch;
  exit_server ();
  CHECK (db_on_server == 0);
  CHECK (memctx_Sa_thread.depth == 0);
  CHECK (memctx_Sa_thread.current == nullptr);
  CHECK (req->epoch != epoch);
  CHECK_FALSE (memctx_Sa_thread.lea_dirty);	/* the heap was cleared */

  /* a request that used the context only: the heap stays clean */
  enter_server ();
  void *again = db_private_alloc (NULL, 200);
  REQUIRE (again != nullptr);
  CHECK (memctx_owns_ptr (again));
  exit_server ();
  CHECK_FALSE (memctx_Sa_thread.lea_dirty);
  CHECK (g_check_failed == 0);
}

TEST_CASE ("S2 a method call's enter and exit nest in the outer request", "[contract]")
{
  setup ();
  enter_server ();
  MEMCTX *req = memctx_Sa_thread.request;
  REQUIRE (req != nullptr);
  char *outer = (char *) db_private_alloc (NULL, 500);
  REQUIRE (outer != nullptr);
  memset (outer, 0x2a, 500);
  const uint32_t epoch = req->epoch;

  /* EXIT_SERVER_IN_METHOD_CALL */
  HL_HEAPID saved_heap = private_heap_id;
  private_heap_id = 0;
  db_on_server = 0;
  /* the method's code: db_on_server 0, the client side's allocations are the workspace's (not ours) */
  /* its server call */
  enter_server ();
  CHECK (db_on_server == 1);
  CHECK (private_heap_id != 0);
  CHECK (private_heap_id != saved_heap);	/* a heap of its own */
  CHECK (memctx_Sa_thread.depth == 2);
  char *inner = (char *) db_private_alloc (NULL, 300);
  REQUIRE (inner != nullptr);
  CHECK (memctx_ptr_context (&memctx_Sa_thread, inner) == req);	/* the outer request's context */
  exit_server ();
  CHECK (db_on_server == 0);
  CHECK (memctx_Sa_thread.depth == 1);
  CHECK (memctx_Sa_thread.current == req);
  CHECK (req->epoch == epoch);	/* no reset */
  CHECK (memctx_ptr_is_live (&memctx_Sa_thread, outer));
  CHECK (filled (outer, 0x2a, 500));
  /* ENTER_SERVER_IN_METHOD_CALL */
  db_on_server = 1;
  private_heap_id = saved_heap;

  db_private_free (NULL, inner);
  CHECK (filled (outer, 0x2a, 500));
  exit_server ();
  CHECK (memctx_Sa_thread.depth == 0);
  CHECK (req->epoch != epoch);
  CHECK_FALSE (memctx_ptr_is_live (&memctx_Sa_thread, outer));
  CHECK (g_check_failed == 0);
}

TEST_CASE ("S3 a request's pointer after its end: free does nothing, realloc refuses", "[contract]")
{
  setup ();
  enter_server ();
  for (int i = 0; i < 10; i++)
    {
      REQUIRE (db_private_alloc (NULL, 24) != nullptr);
    }
  void *late = db_private_alloc (NULL, 3000);
  REQUIRE (late != nullptr);
  exit_server ();

  enter_server ();
  const uint64_t refused = memctx_foreign_free_count ();
  const int checks = g_check_failed;
  db_private_free (NULL, late);
  CHECK (memctx_foreign_free_count () == refused + 1);
  er_clear ();
  CHECK (db_private_realloc (NULL, late, 5000) == nullptr);
  CHECK (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY);
  CHECK (memctx_foreign_free_count () == refused + 2);
#if !defined (NDEBUG)
  CHECK (g_check_failed == checks + 2);
#else
  (void) checks;
#endif
  g_check_failed = checks;
  er_clear ();
  exit_server ();
}

TEST_CASE ("S4 memctx_request_context=no keeps the private heap", "[contract]")
{
  setup ();
  memctx_hook_set_request_enabled (false);
  enter_server ();
  CHECK (memctx_Sa_thread.depth == 1);
  CHECK (memctx_Sa_thread.current == nullptr);
  void *p = db_private_alloc (NULL, 100);
  REQUIRE (p != nullptr);
  CHECK_FALSE (memctx_owns_ptr (p));
  CHECK ((private_user2hl_ptr (p))->magic == PRIVATE_MALLOC_HEADER_MAGIC);
  CHECK (memctx_Sa_thread.lea_dirty);
  db_private_free (NULL, p);
  exit_server ();
  CHECK (memctx_Sa_thread.depth == 0);
  CHECK_FALSE (memctx_Sa_thread.lea_dirty);
  memctx_hook_set_request_enabled (true);
  CHECK (g_check_failed == 0);
}

TEST_CASE ("S5 a request value resized inside a switched window does not end up in the window", "[contract]")
{
  setup ();
  enter_server ();
  MEMCTX *req = memctx_Sa_thread.request;
  REQUIRE (req != nullptr);
  /* the request's value, made before the window is switched */
  char *kept = (char *) db_private_alloc (NULL, 64);
  REQUIRE (kept != nullptr);
  memset (kept, 0x4b, 64);
  CHECK (memctx_ptr_context (&memctx_Sa_thread, kept) == req);

  /* a window, as memoize and the subquery cache switch one while they copy what they keep */
  MEMCTX *window = memctx_create (req, "window", MEMCTX_GENERAL, NULL);
  REQUIRE (window != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, window);
  CHECK (saved == req);
  void *in_window = db_private_alloc (NULL, 64);
  REQUIRE (in_window != nullptr);
  CHECK (memctx_ptr_context (&memctx_Sa_thread, in_window) == window);
  const size_t window_bytes = memctx_mem_allocated (window, false);

  /* resized where it lives: in the request context, whatever is current */
  kept = (char *) db_private_realloc (NULL, kept, 4000);
  REQUIRE (kept != nullptr);
  CHECK (memctx_ptr_context (&memctx_Sa_thread, kept) == req);
  CHECK ((unsigned char) kept[63] == 0x4b);
  /* past memctx_bypass_size: to the base, whose context refuses the size -- the private heap */
  kept = (char *) db_private_realloc (NULL, kept, BYPASS + 1);
  REQUIRE (kept != nullptr);
  CHECK_FALSE (memctx_owns_ptr (kept));
  CHECK ((unsigned char) kept[63] == 0x4b);
  CHECK (memctx_mem_allocated (window, false) == window_bytes);
  CHECK (memctx_Sa_thread.current == window);

  (void) memctx_thread_switch (&memctx_Sa_thread, saved);
  memctx_delete (window);
  db_private_free (NULL, kept);
  exit_server ();
  CHECK (g_check_failed == 0);
}
