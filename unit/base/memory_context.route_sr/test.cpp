/*
 * CBRD-28848 -- db_private_alloc/realloc/free of SERVER_MODE over the request context (src/base/memory_alloc.c with
 * the real memory_context.c, lea heap, thread entry and resource tracker; PR#9229 review, G1-04's missing suite).
 *
 *   A1  [contract] (G1-01) inside a request bracket db_private_realloc (thrd, NULL, n) places the value where
 *       db_private_alloc () does -- the request context -- and does not dirty the private heap; it grows in the
 *       context; outside a bracket the same call takes the private heap as before
 *   A2  [contract] (debug; r4924474637) the resource tracker stays balanced when a value moves out of its context past
 *       memctx_bypass_size: a db_private_*_external () value and a value of the request context are counted once
 *       throughout, a switched window's value (a cache's context: never counted there) is counted at its move and
 *       uncounted by its free -- the request's leak check (pop_track ()) finds nothing.  Holds before the fix too: a debug build
 *       tracks every caller (the external functions pass rc_track true there), so the imbalance the review describes
 *       needs a caller that does not exist; the case keeps the balance from regressing
 *   A3  [contract] (debug; G1-03) a moved value that leaks is reported under its caller's file, not memory_alloc.c
 *       (09b45889b: reported at memory_alloc.c)
 *
 * Real code: memory_context.c (unit under test), memory_alloc.c, lea_heap.c, thread_entry.cpp (the entry's
 * constructor: its private heap and its trackers), resource_tracker.cpp.  Faked: cubthread::get_entry () (the one
 * entry of the test), memctx_check_failed () (counts), memctx_debug_log_bypass () (no log), _er_log_debug () (keeps
 * the text: the tracker's leak report), fi_thread_init () (debug: no fault injection), prm_Def (use_system_malloc=no).  Thread cache 256 KiB, bypass
 * 1 MiB, request context on.
 */
#include "catch.hpp"

#include "memory_alloc.h"
#include "memory_context.h"
#include "error_code.h"
#include "resource_tracker.hpp"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <string>

/* ---- fakes ---- */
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

static std::string g_log;

void
_er_log_debug (const char *, const int, const char *fmt, ...)
{
  g_log += fmt;
  g_log += "\n";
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

/* a debug build's entry constructor sets up its fault injection array: none here */
#if !defined (NDEBUG)
int
fi_thread_init (THREAD_ENTRY *)
{
  return NO_ERROR;
}
#endif /* !NDEBUG */

static cubthread::entry *g_entry;

namespace cubthread
{
  entry &
  get_entry (void)
  {
    return *g_entry;
  }
}

static const size_t BYPASS = (size_t) 1024 * 1024;

static cubthread::entry *
setup ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 256 << 10, BYPASS, true };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  if (g_entry == nullptr)
    {
      g_entry = new cubthread::entry ();	/* never destroyed: its destructor is the server's shutdown */
    }
  REQUIRE (g_entry->private_heap_id != 0);
  /* a case that stopped in its bracket (a REQUIRE) must not fail the next one */
  while (g_entry->memctx.depth > 0)
    {
      db_clear_private_heap (g_entry, 0);
    }
  g_entry->get_alloc_tracker ().clear_all ();
  (void) cubbase::restrack_pop_error ();
  REQUIRE (g_entry->memctx.current == nullptr);
  return g_entry;
}

TEST_CASE ("A1 realloc of NULL inside a bracket takes the request context", "[contract]")
{
  cubthread::entry *thrd = setup ();

  memctx_request_begin (thrd);
  MEMCTX *req = thrd->memctx.request;
  REQUIRE (req != nullptr);
  REQUIRE (thrd->memctx.current == req);
  thrd->memctx.lea_dirty = false;

  char *p = (char *) db_private_realloc (thrd, NULL, 100);
  REQUIRE (p != nullptr);
  CHECK (memctx_owns_ptr (p));
  CHECK (memctx_ptr_is_live (&thrd->memctx, p));
  CHECK (memctx_ptr_context (&thrd->memctx, p) == req);
  CHECK_FALSE (thrd->memctx.lea_dirty);
  memset (p, 0x5a, 100);

  /* it grows where it lives */
  p = (char *) db_private_realloc (thrd, p, 4000);
  REQUIRE (p != nullptr);
  CHECK (memctx_owns_ptr (p));
  CHECK ((unsigned char) p[0] == 0x5a);
  CHECK ((unsigned char) p[99] == 0x5a);
  CHECK_FALSE (thrd->memctx.lea_dirty);
  db_private_free (thrd, p);
  db_clear_private_heap (thrd, 0);	/* the end of the request */
  CHECK (thrd->memctx.current == nullptr);

  /* outside a bracket: the private heap, as before */
  char *q = (char *) db_private_realloc (thrd, NULL, 100);
  REQUIRE (q != nullptr);
  CHECK_FALSE (memctx_owns_ptr (q));
  CHECK (thrd->memctx.lea_dirty);
  db_private_free (thrd, q);
  CHECK (g_check_failed == 0);
}

#if !defined (NDEBUG)
TEST_CASE ("A2 the tracker stays balanced when a value moves out of its context", "[contract]")
{
  cubthread::entry *thrd = setup ();

  cubbase::restrack_set_suppress_assert (true);
  (void) cubbase::restrack_pop_error ();
  memctx_request_begin (thrd);
  REQUIRE (thrd->memctx.request != nullptr);
  thrd->get_alloc_tracker ().push_track ();

  /* an external caller's value: counted once, before and after its move */
  char *e = (char *) db_private_alloc_external (thrd, 1000);
  REQUIRE (e != nullptr);
  REQUIRE (memctx_owns_ptr (e));
  memset (e, 0x33, 1000);
  e = (char *) db_private_realloc_external (thrd, e, BYPASS + 4096);
  REQUIRE (e != nullptr);
  CHECK_FALSE (memctx_owns_ptr (e));
  CHECK ((unsigned char) e[999] == 0x33);
  db_private_free_external (thrd, e);
  CHECK_FALSE (cubbase::restrack_pop_error ());
  /* the request's leak check: the tracker holds nothing */
  g_log.clear ();
  thrd->get_alloc_tracker ().pop_track ();
  CHECK_FALSE (cubbase::restrack_pop_error ());
  {
    INFO (g_log);
    CHECK (g_log.empty ());
  }
  thrd->get_alloc_tracker ().push_track ();

  /* a tracked value of the request context: counted once, where it is */
  char *t = (char *) db_private_alloc (thrd, 1000);
  REQUIRE (t != nullptr);
  REQUIRE (memctx_owns_ptr (t));
  t = (char *) db_private_realloc (thrd, t, BYPASS + 4096);
  REQUIRE (t != nullptr);
  CHECK_FALSE (memctx_owns_ptr (t));
  db_private_free (thrd, t);
  CHECK_FALSE (cubbase::restrack_pop_error ());

  /* a switched window's value (a cache's context, which the tracker does not count): counted at its move, uncounted
   * by its free */
  MEMCTX *window = memctx_create (nullptr, "window", MEMCTX_GENERAL, thrd);
  REQUIRE (window != nullptr);
  MEMCTX *saved = memctx_switch (thrd, window);
  char *r = (char *) db_private_alloc (thrd, 1000);
  REQUIRE (r != nullptr);
  REQUIRE (memctx_ptr_context (&thrd->memctx, r) == window);
  r = (char *) db_private_realloc (thrd, r, BYPASS + 4096);
  REQUIRE (r != nullptr);
  CHECK_FALSE (memctx_owns_ptr (r));
  (void) memctx_switch (thrd, saved);
  db_private_free (thrd, r);
  memctx_delete (window);
  CHECK_FALSE (cubbase::restrack_pop_error ());

  /* the request's leak check */
  g_log.clear ();
  thrd->get_alloc_tracker ().pop_track ();
  CHECK_FALSE (cubbase::restrack_pop_error ());
  INFO (g_log);
  CHECK (g_log.empty ());
  db_clear_private_heap (thrd, 0);
  cubbase::restrack_set_suppress_assert (false);
  CHECK (g_check_failed == 0);
}

TEST_CASE ("A3 a moved value that leaks is reported under its caller", "[contract]")
{
  cubthread::entry *thrd = setup ();

  cubbase::restrack_set_suppress_assert (true);
  (void) cubbase::restrack_pop_error ();
  memctx_request_begin (thrd);
  REQUIRE (thrd->memctx.request != nullptr);
  thrd->get_alloc_tracker ().push_track ();

  char *t = (char *) db_private_alloc (thrd, 1000);
  REQUIRE (t != nullptr);
  REQUIRE (memctx_owns_ptr (t));
  t = (char *) db_private_realloc (thrd, t, BYPASS + 4096);
  REQUIRE (t != nullptr);
  REQUIRE_FALSE (memctx_owns_ptr (t));

  /* not freed: the request's leak check reports it, by the caller's file */
  g_log.clear ();
  thrd->get_alloc_tracker ().pop_track ();
  CHECK (cubbase::restrack_pop_error ());
  INFO (g_log);
  CHECK (g_log.find ("test.cpp") != std::string::npos);
  CHECK (g_log.find ("memory_alloc.c") == std::string::npos);

  db_private_free (thrd, t);	/* the tracker is off now (no level): only the heap sees it */
  db_clear_private_heap (thrd, 0);
  (void) cubbase::restrack_pop_error ();
  cubbase::restrack_set_suppress_assert (false);
}
#endif /* !NDEBUG */
