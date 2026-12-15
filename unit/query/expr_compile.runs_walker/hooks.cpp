/* unitseam appendix for src/query/expr_compile.c: the walkers eb_build_filter () asks through
 * expr_scan_pred_kid_has_side_effect () / expr_scan_pred_kid_runs_query () are TU-static.
 *
 * The question's type changed in develop 2c48c513d (CBRD-28426, #8782): EXPR_RUNS_WHAT was an enum passed by value
 * (expr_regu_runs (regu, EXPR_RUNS_QUERY)); it is now a struct { EXPR_RUNS_KIND kind; const XASL_NODE *block; }
 * passed by pointer, the block being the one whose scans evaluate the row (NULL: no block known).  The two
 * overloads below pick whichever form the revision has (the other one fails deduction), so the suite builds on
 * both.  With the old form the block is ignored -- the old walker had no block. */

template < typename W, typename N >
static auto
unitseam_runs_call (bool (*f) (const N *, const W *), const N * node, decltype (W {}.kind) kind,
		    const XASL_NODE * block)->decltype (W {}.block, true)
{
  W w {};
  w.kind = kind;
  w.block = block;
  return f (node, &w);
}

template < typename W, typename N >
static bool
unitseam_runs_call (bool (*f) (const N *, W), const N * node, W kind, const XASL_NODE * block)
{
  (void) block;
  return f (node, kind);
}

bool
unitseam_regu_runs_query (const REGU_VARIABLE * regu)
{
  return unitseam_runs_call (expr_regu_runs, regu, EXPR_RUNS_QUERY, NULL);
}

bool
unitseam_regu_runs_query_in_block (const REGU_VARIABLE * regu, const XASL_NODE * block)
{
  return unitseam_runs_call (expr_regu_runs, regu, EXPR_RUNS_QUERY, block);
}

bool
unitseam_regu_runs_side_effect (const REGU_VARIABLE * regu)
{
  return unitseam_runs_call (expr_regu_runs, regu, EXPR_RUNS_SIDE_EFFECT, NULL);
}

bool
unitseam_pred_runs_query (const PRED_EXPR * pr)
{
  return unitseam_runs_call (expr_pred_runs, pr, EXPR_RUNS_QUERY, NULL);
}

bool
unitseam_pred_runs_side_effect (const PRED_EXPR * pr)
{
  return unitseam_runs_call (expr_pred_runs, pr, EXPR_RUNS_SIDE_EFFECT, NULL);
}
