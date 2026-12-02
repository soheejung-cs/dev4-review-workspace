/*
 * PR#8882 (CBRD-28555) -- qexec_clear_access_spec_list (), src/query/query_executor.c (server).
 *
 * partition_prune_spec_for_row () loads a pruning context on a spec (spec->row_pruning) in the private heap of the
 * thread that runs the spec. develop (2c48c513d) freed it only under !except_trace, and except_trace is true only on
 * the parallel aptr task's clear (qexec_clear_xasl_for_parallel_aptr (), query_executor.c:3495-3496 at 76a596dd2),
 * so the worker left it to the main thread, which freed it into the worker's heap. The PR frees it whatever
 * except_trace says; the traces (scan_stats, partition_stats) and parts stay under !except_trace.
 *
 * Fakes (test.cpp): partition_clear_spec_row_pruning () records the spec it gets and frees/NULLs row_pruning as the
 * real one does (partition.c:4050-4057); scan_batch_keep_free (), scan_heap_scan_page_list_free () and
 * pr_clear_value () do nothing. Specs are calloc'd: s_id.type S_VALUES_SCAN and type TARGET_REGUVAL_LIST, whose
 * cases do nothing, no predicates, no val_list.
 */
#include "catch.hpp"
#include "xasl.h"
#include "scan_manager.h"
#include <cstdlib>
#include <cstring>
#include <vector>

int unitseam_clear_access_spec_list (THREAD_ENTRY * thread_p, XASL_NODE * xasl, ACCESS_SPEC_TYPE * list,
				     bool except_trace, bool for_parallel_aptr);

/* ---------------------------------------------------------------- fakes */
static std::vector<ACCESS_SPEC_TYPE *> g_cleared;

void
partition_clear_spec_row_pruning (access_spec_node * spec)
{
  g_cleared.push_back (spec);
  if (spec->row_pruning != NULL)
    {
      free (spec->row_pruning);
      spec->row_pruning = NULL;
    }
}

void
scan_batch_keep_free (THREAD_ENTRY *, ACCESS_SPEC_TYPE *)
{
}

void
scan_heap_scan_page_list_free (THREAD_ENTRY *, ACCESS_SPEC_TYPE *)
{
}

int
pr_clear_value (DB_VALUE *)
{
  return NO_ERROR;
}

/* ---------------------------------------------------------------- fixture */
static ACCESS_SPEC_TYPE *
make_spec (bool with_context, bool with_parts)
{
  ACCESS_SPEC_TYPE *p = (ACCESS_SPEC_TYPE *) calloc (1, sizeof (ACCESS_SPEC_TYPE));
  p->type = TARGET_REGUVAL_LIST;
  p->s_id.type = S_VALUES_SCAN;
  if (with_context)
    {
      p->row_pruning = (struct pruning_context *) malloc (64);
    }
  if (with_parts)
    {
      p->parts = (PARTITION_SPEC_TYPE *) calloc (2, sizeof (PARTITION_SPEC_TYPE));
      p->curent = p->parts;
      p->pruned = true;
    }
  return p;
}

static XASL_NODE *
make_xasl ()
{
  return (XASL_NODE *) calloc (1, sizeof (XASL_NODE));
}

TEST_CASE ("[contract] main thread's final clear (except_trace false): the per-row pruning context and parts go",
	   "[spec_row_pruning]")
{
  g_cleared.clear ();
  XASL_NODE *x = make_xasl ();
  ACCESS_SPEC_TYPE *s = make_spec (true, true);

  unitseam_clear_access_spec_list (NULL, x, s, false, false);

  REQUIRE (g_cleared.size () == 1);
  CHECK (g_cleared[0] == s);
  CHECK (s->row_pruning == NULL);
  CHECK (s->parts == NULL);
  CHECK (s->pruned == false);
  free (s);
  free (x);
}

TEST_CASE ("[contract] parallel aptr task's clear (except_trace true): the pruning context goes on that thread, "
	   "the parts and traces stay (base: the context is left for the main thread)", "[spec_row_pruning]")
{
  g_cleared.clear ();
  XASL_NODE *x = make_xasl ();
  ACCESS_SPEC_TYPE *s = make_spec (true, true);
  PARTITION_SPEC_TYPE *parts = s->parts;

  unitseam_clear_access_spec_list (NULL, x, s, true, true);

  REQUIRE (g_cleared.size () == 1);
  CHECK (s->row_pruning == NULL);
  CHECK (s->parts == parts);	/* !except_trace keeps it */
  CHECK (s->pruned == true);
  free (parts);
  free (s);
  free (x);
}

TEST_CASE ("[contract] boundary: every spec of the list is cleared once on either path; a spec without a context and "
	   "a second clear after the worker's are no-ops (no double free)", "[spec_row_pruning]")
{
  for (int et = 0; et < 2; et++)
    {
      g_cleared.clear ();
      XASL_NODE *x = make_xasl ();
      ACCESS_SPEC_TYPE *a = make_spec (true, false);
      ACCESS_SPEC_TYPE *b = make_spec (false, false);
      a->next = b;

      unitseam_clear_access_spec_list (NULL, x, a, et == 1, et == 1);
      REQUIRE (g_cleared.size () == 2);
      CHECK (g_cleared[0] == a);
      CHECK (g_cleared[1] == b);
      CHECK (a->row_pruning == NULL);

      /* the main thread's final clear after the worker's: nothing left to free */
      unitseam_clear_access_spec_list (NULL, x, a, false, false);
      CHECK (a->row_pruning == NULL);
      free (b);
      free (a);
      free (x);
    }
}
