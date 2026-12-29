/*
 * PR#9211 (CBRD-28697) -- qexec_orderby_can_stream (), src/query/query_executor.c (server).
 *
 * It keeps the sorted list file when the parent scan of that list could be parallel: it sizes the list from
 * xasl->list_id (page_cnt, scaled by the sort limit) and asks scan_list_may_open_parallel () (px_scan.cpp).  When the
 * rows were pushed to the sort as they were made (qexec_orderby_push_open ()), list_id holds none of them -- only the
 * tuples a sort record cannot carry -- so the size it asks with is 0 pages, whatever the input was.
 *
 * Fake: scan_list_may_open_parallel () records the page count it is asked with and answers as
 * compute_parallel_degree () does past its threshold check with a hint of 4 on the parent's spec: parallel from
 * PAGE_THRESHOLD pages on, never below (px_parallel.cpp: num_pages < page_threshold returns 0 before the hint).
 * THREAD_ENTRY is zeroed: m_px_orig_thread_entry NULL, not a parallel worker.
 */
#include "catch.hpp"
#include "xasl.h"
#include "query_list.h"
#include "thread_entry.hpp"
#include <cstdlib>
#include <cstring>

bool unitseam_orderby_can_stream (THREAD_ENTRY * thread_p, XASL_NODE * xasl, int limit);

static const UINT64 PAGE_THRESHOLD = 32;
static UINT64 g_asked_pages = (UINT64) -1;

extern "C" bool
scan_list_may_open_parallel (XASL_NODE * xasl, ACCESS_SPEC_TYPE * spec, UINT64 num_pages)
{
  (void) xasl;
  (void) spec;
  g_asked_pages = num_pages;
  return num_pages >= PAGE_THRESHOLD;
}

static THREAD_ENTRY *
thread0 ()
{
  static char buf[sizeof (THREAD_ENTRY)];
  memset (buf, 0, sizeof (buf));
  return reinterpret_cast<THREAD_ENTRY *> (buf);
}

static XASL_NODE *
block (INT64 tuples, int pages)
{
  XASL_NODE *parent = static_cast<XASL_NODE *> (calloc (1, sizeof (XASL_NODE)));
  parent->type = BUILDLIST_PROC;
  parent->spec_list = static_cast<ACCESS_SPEC_TYPE *> (calloc (1, sizeof (ACCESS_SPEC_TYPE)));
  XASL_NODE *x = static_cast<XASL_NODE *> (calloc (1, sizeof (XASL_NODE)));
  x->type = BUILDLIST_PROC;
  x->orderby_stream_reader = parent;
  x->list_id = static_cast<QFILE_LIST_ID *> (calloc (1, sizeof (QFILE_LIST_ID)));
  x->list_id->tuple_cnt = tuples;
  x->list_id->page_cnt = pages;
  return x;
}

TEST_CASE ("a sorted list of 1000 pages that the parent could scan in parallel is kept (stage 1: the rows are in "
	   "list_id)", "[contract]")
{
  XASL_NODE *x = block (100000, 1000);
  CHECK_FALSE (unitseam_orderby_can_stream (thread0 (), x, -1));
  CHECK (g_asked_pages == 1000);
}

TEST_CASE ("the sort limit scales the pages: LIMIT 10 of 100000 rows over 1000 pages streams", "[contract]")
{
  XASL_NODE *x = block (100000, 1000);
  CHECK (unitseam_orderby_can_stream (thread0 (), x, 10));
  CHECK (g_asked_pages == 0);
}

TEST_CASE ("G2-F1 push path: the rows went to the sort, list_id is empty, and the parent's parallel scan is judged "
	   "on 0 pages -- the same 100000 rows stream (PASS = the exclusion is not applied)", "[defect]")
{
  XASL_NODE *x = block (0, 0);
  CHECK (unitseam_orderby_can_stream (thread0 (), x, -1));
  CHECK (g_asked_pages == 0);
}
