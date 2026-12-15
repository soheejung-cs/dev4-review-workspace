/*
 * CBRD-28848 redesign, step 2 -- memctx_row_window, the temporary switch for measuring the row window of a scan's data
 * filter (src/query/scan_manager.c scan_memctx_start (), SA_MODE).
 *
 *   S1 [contract] the default (yes): a heap scan whose data filter qualifies takes a row context under the running
 *      execution's context -- a ROW context that is not a closed arena (its values are freed through
 *      db_private_free ()) -- and its data filter points to it; the scan's close deletes it
 *   S2 [contract] memctx_row_window=no: the same scan takes no row context -- none is created, the data filter has
 *      none (eval_data_filter () opens no window), the open is decided as "does not qualify" -- and its close has
 *      nothing to delete
 *   S3 [contract] the switch is read when a scan is opened: a scan that has its window keeps it over a rescan after
 *      the parameter turned no; a scan opened then takes none, also after the parameter turned yes again (decided once
 *      per open); a scan opened after that takes one
 *   S4 [contract] yes changes nothing else: a data filter that does not qualify takes no row context, and a scan on a
 *      thread that runs no execution takes none
 *
 * Real code: scan_manager.c (unit under test: scan_memctx_start (), scan_memctx_close (), reached through hooks.cpp),
 * memory_context.c (extra).  Faked: prm_Def (a zeroed table of the real layout; the memctx_row_window entry a
 * boolean), eval_pred_row_ctx_eligible () (what the case says, counted).  The scan is a zeroed SCAN_ID of type
 * S_HEAP_SCAN with a data filter that has a predicate and an evaluation function (neither is called).
 */
#include "catch.hpp"

#include <cstring>

#include "memory_context.h"
#include "query_evaluator.h"
#include "scan_manager.h"
#include "system_parameter.h"
#include "error_code.h"

alignas (16) unsigned char ut_prm_def_bytes[sizeof (SYSPRM_PARAM) * (PRM_LAST_ID + 1)] __asm__ ("prm_Def");

static void
set_row_window (bool on)
{
  SYSPRM_PARAM *p = &((SYSPRM_PARAM *) ut_prm_def_bytes)[PRM_ID_MEMCTX_ROW_WINDOW];

  p->id = PRM_ID_MEMCTX_ROW_WINDOW;
  p->datatype = PRM_BOOLEAN;
  p->static_flag = 0;
  p->value.v.b = on;
}

static bool g_eligible = true;
static int g_eligible_asked = 0;

bool
eval_pred_row_ctx_eligible (const PRED_EXPR *)
{
  g_eligible_asked++;
  return g_eligible;
}

static DB_LOGICAL
never_called (THREAD_ENTRY *, const PRED_EXPR *, val_descr *, OID *)
{
  return V_ERROR;
}

extern void ut_scan_memctx_start (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern void ut_scan_memctx_close (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);

static void
backend ()
{
  /* enable, thread cache 256 KiB, bypass 1 MiB, no request context */
  static const MEMCTX_CONFIG config = { true, (size_t) 256 * 1024, (size_t) 1024 * 1024, false };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
}

/* a predicate's address: the start only tests the pointer and hands it to the faked eligibility test */
alignas (16) static unsigned char g_pred_bytes[64];

/* a scan as scan_open_heap_scan () leaves it for scan_start_scan (): no row context yet, the open not decided */
static void
open_scan (SCAN_ID * scan_id)
{
  memset ((void *) scan_id, 0, sizeof (*scan_id));
  scan_id->type = S_HEAP_SCAN;
  scan_id->s.hsid.scan_pred.pred_expr = (PRED_EXPR *) g_pred_bytes;
  scan_id->s.hsid.scan_pred.pr_eval_fnc = never_called;
}

struct execution
{
  MEMCTX exec;

  execution ()
  {
    REQUIRE (memctx_init_lazy (&exec, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
    memctx_Sa_thread.query = &exec;
  }
  ~execution ()
  {
    memctx_delete (&exec);
    memctx_Sa_thread.query = nullptr;
  }
};

TEST_CASE ("S1 by default a qualifying data filter takes a row window", "[contract]")
{
  backend ();
  set_row_window (true);
  g_eligible = true;
  const int live = memctx_Sa_thread.live_contexts;
  {
    execution e;
    SCAN_ID scan;
    open_scan (&scan);
    ut_scan_memctx_start (nullptr, &scan);
    REQUIRE (scan.memctx_row != nullptr);
    CHECK (scan.memctx_row_state == 1);
    CHECK (scan.s.hsid.scan_pred.row_ctx == scan.memctx_row);
    CHECK (scan.memctx_row->kind == MEMCTX_ROW);
    CHECK ((scan.memctx_row->flags & MEMCTX_FLAG_CLOSED) == 0);	/* a window, not a closed arena */
    CHECK (scan.memctx_row->parent == &e.exec);
    CHECK (memctx_Sa_thread.live_contexts == live + 2);	/* the execution's and the scan's */

    /* the window may be current, as eval_data_filter () makes it, and a free of what it gave does nothing */
    MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, scan.memctx_row);
    void *v = memctx_alloc (memctx_Sa_thread.current, 40);
    REQUIRE (v != nullptr);
    (void) memctx_thread_switch (&memctx_Sa_thread, saved);
    const uint64_t refused = memctx_foreign_free_count ();
    CHECK_FALSE (memctx_free_checked (&memctx_Sa_thread, v));
    CHECK (memctx_foreign_free_count () == refused);

    ut_scan_memctx_close (nullptr, &scan);
    CHECK (scan.memctx_row == nullptr);
    CHECK (scan.s.hsid.scan_pred.row_ctx == nullptr);
    CHECK (memctx_Sa_thread.live_contexts == live + 1);
  }
  CHECK (memctx_Sa_thread.live_contexts == live);
}

TEST_CASE ("S2 memctx_row_window=no: the scan takes no row context", "[contract]")
{
  backend ();
  set_row_window (false);
  g_eligible = true;
  const int live = memctx_Sa_thread.live_contexts;
  {
    execution e;
    SCAN_ID scan;
    open_scan (&scan);
    const size_t held = memctx_Sa_thread.mem_allocated;
    ut_scan_memctx_start (nullptr, &scan);
    CHECK (scan.memctx_row == nullptr);
    CHECK (scan.s.hsid.scan_pred.row_ctx == nullptr);	/* eval_data_filter () opens no window */
    CHECK (scan.memctx_row_state == 2);
    CHECK (scan.memctx_query == nullptr);
    /* the lazy execution context was not even set up: nothing was made under it */
    CHECK (memctx_Sa_thread.live_contexts == live);
    CHECK (memctx_Sa_thread.mem_allocated == held);
    /* a rescan: still none */
    ut_scan_memctx_start (nullptr, &scan);
    CHECK (scan.memctx_row == nullptr);
    ut_scan_memctx_close (nullptr, &scan);
    CHECK (scan.memctx_row == nullptr);
    CHECK (memctx_Sa_thread.live_contexts == live);
  }
  CHECK (memctx_Sa_thread.live_contexts == live);
  set_row_window (true);
}

TEST_CASE ("S3 the switch is read when a scan is opened", "[contract]")
{
  backend ();
  set_row_window (true);
  g_eligible = true;
  const int live = memctx_Sa_thread.live_contexts;
  {
    execution e;
    SCAN_ID with, without, later;

    open_scan (&with);
    ut_scan_memctx_start (nullptr, &with);
    MEMCTX *window = with.memctx_row;
    REQUIRE (window != nullptr);

    set_row_window (false);
    /* a rescan of the scan that has its window: kept */
    ut_scan_memctx_start (nullptr, &with);
    CHECK (with.memctx_row == window);
    CHECK (with.s.hsid.scan_pred.row_ctx == window);
    /* a scan opened now: none */
    open_scan (&without);
    ut_scan_memctx_start (nullptr, &without);
    CHECK (without.memctx_row == nullptr);
    CHECK (without.memctx_row_state == 2);

    set_row_window (true);
    /* decided once per open: its rescan takes none either */
    ut_scan_memctx_start (nullptr, &without);
    CHECK (without.memctx_row == nullptr);
    /* a scan opened after: one */
    open_scan (&later);
    ut_scan_memctx_start (nullptr, &later);
    CHECK (later.memctx_row != nullptr);
    CHECK (later.memctx_row != window);

    ut_scan_memctx_close (nullptr, &later);
    ut_scan_memctx_close (nullptr, &without);
    ut_scan_memctx_close (nullptr, &with);
    CHECK (memctx_Sa_thread.live_contexts == live + 1);
  }
  CHECK (memctx_Sa_thread.live_contexts == live);
}

TEST_CASE ("S4 yes changes nothing else: no window for a filter that does not qualify, none without an execution", "[contract]")
{
  backend ();
  set_row_window (true);
  const int live = memctx_Sa_thread.live_contexts;
  {
    execution e;
    SCAN_ID scan;

    g_eligible = false;
    open_scan (&scan);
    const int asked = g_eligible_asked;
    ut_scan_memctx_start (nullptr, &scan);
    CHECK (scan.memctx_row == nullptr);
    CHECK (scan.memctx_row_state == 2);
    CHECK (g_eligible_asked == asked + 1);
    ut_scan_memctx_start (nullptr, &scan);	/* a rescan does not ask again */
    CHECK (g_eligible_asked == asked + 1);
    ut_scan_memctx_close (nullptr, &scan);
    g_eligible = true;

    /* a list scan has no data filter of this kind */
    SCAN_ID list;
    open_scan (&list);
    list.type = S_LIST_SCAN;
    ut_scan_memctx_start (nullptr, &list);
    CHECK (list.memctx_row == nullptr);
  }
  /* no execution on the thread (a parallel scan's worker): no window, the open not decided */
  SCAN_ID scan;
  open_scan (&scan);
  ut_scan_memctx_start (nullptr, &scan);
  CHECK (scan.memctx_row == nullptr);
  CHECK (scan.memctx_row_state == 0);
  CHECK (memctx_Sa_thread.live_contexts == live);
}
