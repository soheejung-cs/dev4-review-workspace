/*
 * CBRD-29096 (PR#9304) -- two predicates of src/optimizer/query_planner.c (CS_MODE), reached through hooks.cpp:
 *   qo_plan_drives_limit_only (): a plan of a join whose outermost scan of its nested loops (IDX or NL joins, walked
 *     through their outers) is an index scan charged for a share of its rows (limit_scan_fraction < 1), in a query
 *     of two or more nodes that can stop at its LIMIT (planner->can_apply_limit_card). A hash or merge join stops
 *     the walk. A single-table query's discounted scan is not one: it competes with the other plans as any.
 *   qo_scan_has_data_filter (): a scan leaves a term to the heap row when any of its sarged terms is of another class
 *     than QO_TC_TOTALLY_AFTER_JOIN (the inst_num () term a LIMIT is rewritten into).
 * Real code: the TU, query_bitset.c. Structures: calloc'ed; only the fields the predicates read are set.
 */
#include "catch.hpp"
#include "config.h"
#include "parser.h"
#include "optimizer.h"
#include "query_graph.h"
#include "query_planner.h"
#include "query_bitset.h"
#include <vector>
#include <cstdlib>

bool unitseam_plan_drives_limit_only (QO_PLAN * plan);
bool unitseam_scan_has_data_filter (QO_PLAN * plan);

namespace
{
  struct scene
  {
    std::vector<void *> mem;
    QO_ENV *env;
    QO_PLANNER *planner;
    QO_INFO *info;

    void *alloc (size_t n)
    {
      void *p = calloc (1, n);
      mem.push_back (p);
      return p;
    }

    scene (int nnodes, bool can_limit, int nterms = 4)
    {
      env = (QO_ENV *) alloc (sizeof (QO_ENV));
      env->Nnodes = nnodes;
      env->Nterms = nterms;
      env->terms = (QO_TERM *) alloc (sizeof (QO_TERM) * nterms);
      planner = (QO_PLANNER *) alloc (sizeof (QO_PLANNER));
      planner->can_apply_limit_card = can_limit;
      env->planner = planner;
      info = (QO_INFO *) alloc (sizeof (QO_INFO));
      info->env = env;
      info->planner = planner;
    }

    ~scene ()
    {
      for (void *p : mem)
	{
	  free (p);
	}
    }

    QO_PLAN *scan (double fraction)
    {
      QO_PLAN *p = (QO_PLAN *) alloc (sizeof (QO_PLAN));
      p->plan_type = QO_PLANTYPE_SCAN;
      p->plan_un.scan.scan_method = QO_SCANMETHOD_INDEX_SCAN;
      p->info = info;
      p->limit_scan_fraction = fraction;
      bitset_init (&p->sarged_terms, env);
      return p;
    }

    QO_PLAN *join (QO_JOINMETHOD method, QO_PLAN * outer, QO_PLAN * inner)
    {
      QO_PLAN *p = (QO_PLAN *) alloc (sizeof (QO_PLAN));
      p->plan_type = QO_PLANTYPE_JOIN;
      p->plan_un.join.join_method = method;
      p->plan_un.join.outer = outer;
      p->plan_un.join.inner = inner;
      p->info = info;
      p->limit_scan_fraction = 1.0;
      return p;
    }
  };
}

TEST_CASE ("C1 [contract] a discounted index scan of a join that can stop at its LIMIT drives it only", "[contract]")
{
  scene s (2, true);
  CHECK (unitseam_plan_drives_limit_only (s.scan (0.01)));
  /* boundary: a scan charged whole is no LIMIT-drive plan */
  CHECK_FALSE (unitseam_plan_drives_limit_only (s.scan (1.0)));
}

TEST_CASE ("C2 [contract] a single-table query's discounted scan competes as any plan", "[contract]")
{
  scene s (1, true);
  CHECK_FALSE (unitseam_plan_drives_limit_only (s.scan (0.01)));
}

TEST_CASE ("C3 [contract] a query that cannot stop at its LIMIT has no LIMIT-drive plan", "[contract]")
{
  scene s (2, false);
  CHECK_FALSE (unitseam_plan_drives_limit_only (s.scan (0.01)));
}

TEST_CASE ("C4 [contract] nested loops are walked through their outers, IDX and NL joins alike", "[contract]")
{
  scene s (3, true);
  QO_PLAN *drive = s.scan (0.01);
  QO_PLAN *idx = s.join (QO_JOINMETHOD_IDX_JOIN, drive, s.scan (1.0));
  CHECK (unitseam_plan_drives_limit_only (idx));
  CHECK (unitseam_plan_drives_limit_only (s.join (QO_JOINMETHOD_NL_JOIN, idx, s.scan (1.0))));
  /* boundary: the discounted scan on the inner side does not make the join one */
  CHECK_FALSE (unitseam_plan_drives_limit_only (s.join (QO_JOINMETHOD_IDX_JOIN, s.scan (1.0), drive)));
}

TEST_CASE ("C5 [contract] a hash or merge join stops the walk", "[contract]")
{
  scene s (3, true);
  QO_PLAN *drive = s.scan (0.01);
  QO_PLAN *hash = s.join (QO_JOINMETHOD_HASH_JOIN, drive, s.scan (1.0));
  CHECK_FALSE (unitseam_plan_drives_limit_only (hash));
  CHECK_FALSE (unitseam_plan_drives_limit_only (s.join (QO_JOINMETHOD_IDX_JOIN, hash, s.scan (1.0))));
  CHECK_FALSE (unitseam_plan_drives_limit_only (s.join (QO_JOINMETHOD_MERGE_JOIN, drive, s.scan (1.0))));
}

TEST_CASE ("C6 [contract] only a sarged term of another class than totally-after-join is a heap filter", "[contract]")
{
  scene s (1, true);
  s.env->terms[0].term_class = QO_TC_TOTALLY_AFTER_JOIN;
  s.env->terms[1].term_class = QO_TC_SARG;
  s.env->terms[2].term_class = QO_TC_OTHER;

  QO_PLAN *none = s.scan (1.0);
  CHECK_FALSE (unitseam_scan_has_data_filter (none));

  QO_PLAN *inst = s.scan (1.0);
  bitset_add (&inst->sarged_terms, 0);
  CHECK_FALSE (unitseam_scan_has_data_filter (inst));

  QO_PLAN *sarg = s.scan (1.0);
  bitset_add (&sarg->sarged_terms, 0);
  bitset_add (&sarg->sarged_terms, 1);
  CHECK (unitseam_scan_has_data_filter (sarg));

  QO_PLAN *other = s.scan (1.0);
  bitset_add (&other->sarged_terms, 2);
  CHECK (unitseam_scan_has_data_filter (other));
}
