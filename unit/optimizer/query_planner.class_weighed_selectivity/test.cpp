/*
 * PR#9193 (CBRD-28746) B-5 -- qo_expr_selectivity () of src/optimizer/query_planner.c (CS_MODE) over a column of a
 * class hierarchy (SELECT ... FROM ALL c).
 *   head ff95ea965: a column whose node has more than one class keeps the histogram, NULL fraction and NDV of each
 *                   class (QO_ATTR_INFO.class_stats, filled by qo_get_attr_class_stats () in query_graph.c). A term
 *                   over it is priced once per class with that class's statistics in place of the column's, and the
 *                   selectivities are weighed by the rows of each class (qo_class_weighed_selectivity ()):
 *                   SUM (rows_i * sel_i) / SUM (rows_i). A class without a histogram is priced by its own NDV; with
 *                   no row in any class the classes weigh the same. A join term between two hierarchies is priced
 *                   for each pair of their classes; two columns of one node come from the same class.
 *   base e6d2c2975 (the PR before this fix) priced a hierarchy by the NDV of all its classes; develop d0cfb4d37 by the
 *                   histogram of the last class. Neither has class_stats, so the suite does not apply there.
 *
 * Real code: the TU (qo_expr_selectivity, qo_expr_selectivity_internal, qo_class_weighed_selectivity, qo_class_rows,
 * qo_equal_selectivity, qo_index_cardinality, qo_or_selectivity, qo_not_selectivity, qo_classify,
 * qo_strip_value_preserving_cast, the IS NULL and NULL-fraction code of qo_expr_selectivity_internal).
 * Fakes (other TUs, strong definitions here):
 *   lookup_node (), lookup_seg () (query_graph.c): the node and segment the scene registered for the name's spec_id
 *     and column, NULL for any other name (as the real ones for a name of an enclosing scope);
 *   pt_get_end_path_node () (parser_support.c): the real body (follows PT_DOT_ arg2);
 *   histogram_get_equal_selectivity () (histogram_cl.cpp): fails when the name carries no histogram; otherwise the
 *     selectivity the scene gave that histogram for the constant -- non-null-conditional, as the real one returns
 *     (the caller multiplies by 1 - null_frequency). The real one reads an HST2 blob; the scene's numbers stand for
 *     what it would read (the B-5 case uses its 1 / total_rows floor for a value it never saw);
 *   histogram_get_join_selectivity (): fails unless both names carry a histogram; otherwise the scene's value for
 *     the pair. Every probe records the histogram and NULL fraction the name carried at the call.
 * Structures: calloc'ed QO_ENV (has_class_stats), QO_NODE (QO_CLASS_INFO entries with self_allocated CLASS_STATS:
 * heap_num_objects only), QO_SEGMENT (QO_ATTR_INFO: ndv, not indexed, class_stats), PT_NODEs (PT_EXPR, PT_NAME,
 * PT_VALUE of PT_TYPE_INTEGER whose db_value.data.i is the constant -- the fake reads it, nothing else does).
 */
#include "catch.hpp"
#include "config.h"
#include "parser.h"
#include "optimizer.h"
#include "query_graph.h"
#include "query_planner.h"
#include "statistics.h"
#include "histogram_cl.hpp"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{
  struct fake_histogram
  {
    DB_VALUE blob;		/* its address is the histogram a name carries */
    std::map<int, double> eq;	/* equality selectivity per constant */
    double other;		/* for any other constant */
  };

  struct probe
  {
    DB_VALUE *histogram;
    double null_frequency;
    DB_VALUE *rhs_histogram;	/* join probes */
  };

  std::map<DB_VALUE *, fake_histogram *> g_histograms;
  std::map<std::pair<DB_VALUE *, DB_VALUE *>, double> g_join_sel;
  std::map<UINTPTR, QO_NODE *> g_nodes;
  std::map<std::pair<UINTPTR, std::string>, QO_SEGMENT *> g_segs;
  std::vector<probe> g_probes;

  void reset_fakes ()
  {
    g_histograms.clear ();
    g_join_sel.clear ();
    g_nodes.clear ();
    g_segs.clear ();
    g_probes.clear ();
  }
}

/* ---- fakes of the other TUs ---- */

QO_NODE *
lookup_node (PT_NODE * attr, QO_ENV * env, PT_NODE ** entity)
{
  (void) env;
  *entity = NULL;
  if (attr == NULL || attr->node_type != PT_NAME)
    {
      return NULL;
    }
  auto it = g_nodes.find (attr->info.name.spec_id);
  return it == g_nodes.end ()? NULL : it->second;
}

QO_SEGMENT *
lookup_seg (QO_NODE * head, PT_NODE * name, QO_ENV * env)
{
  (void) head;
  (void) env;
  auto it = g_segs.find (std::make_pair (name->info.name.spec_id, std::string (name->info.name.original)));
  return it == g_segs.end ()? NULL : it->second;
}

PT_NODE *
pt_get_end_path_node (PT_NODE * node)
{
  while (node != NULL && node->node_type == PT_DOT_)
    {
      node = node->info.dot.arg2;
    }
  return node;
}

void
histogram_get_equal_selectivity (PT_NODE * lhs, DB_VALUE * rhs_db_value, double *selectivity, bool * success)
{
  g_probes.push_back (probe { lhs->info.name.histogram, lhs->info.name.null_frequency, NULL });
  auto it = g_histograms.find (lhs->info.name.histogram);
  if (lhs->info.name.histogram == NULL || it == g_histograms.end ())
    {
      *success = false;
      return;
    }
  auto v = it->second->eq.find (rhs_db_value->data.i);
  *selectivity = (v == it->second->eq.end ())? it->second->other : v->second;
  *success = true;
}

void
histogram_get_join_selectivity (PT_NODE * lhs, PT_NODE * rhs, double *selectivity, bool * success)
{
  g_probes.push_back (probe { lhs->info.name.histogram, lhs->info.name.null_frequency, rhs->info.name.histogram });
  auto it = g_join_sel.find (std::make_pair (lhs->info.name.histogram, rhs->info.name.histogram));
  if (lhs->info.name.histogram == NULL || rhs->info.name.histogram == NULL || it == g_join_sel.end ())
    {
      *success = false;
      return;
    }
  *selectivity = it->second;
  *success = true;
}

/* ---- scenes ---- */

namespace
{
  /* the statistics of a column in one class; hist NULL = the class has no histogram of it */
  struct class_col
  {
    fake_histogram *hist;
    double null_frequency;
    INT64 ndv;
  };

  struct scene
  {
    QO_ENV *env;
    std::vector<void *> owned;

    scene ()
    {
      reset_fakes ();
      env = (QO_ENV *) calloc (1, sizeof (QO_ENV));
      env->parser = (PARSER_CONTEXT *) calloc (1, sizeof (PARSER_CONTEXT));
      env->has_class_stats = true;
      owned.push_back (env->parser);
    }

    ~scene ()
    {
      for (void *p : owned)
	{
	  free (p);
	}
      for (auto &h : g_histograms)
	{
	  delete h.second;
	}
      free (env);
      reset_fakes ();
    }

    template < typename T > T * alloc (size_t n = 1)
    {
      T *p = (T *) calloc (n, sizeof (T));
      owned.push_back (p);
      return p;
    }

    fake_histogram *hist (std::map<int, double> eq, double other = 0.0)
    {
      fake_histogram *h = new fake_histogram ();
      h->eq = eq;
      h->other = other;
      g_histograms[&h->blob] = h;
      return h;
    }

    /* a node (one spec) of classes with these rows */
    QO_NODE *node (UINTPTR spec_id, std::vector<double> rows)
    {
      QO_NODE *n = alloc<QO_NODE> ();
      size_t sz = sizeof (QO_CLASS_INFO) + (rows.size () - 1) * sizeof (QO_CLASS_INFO_ENTRY);
      QO_CLASS_INFO *info = (QO_CLASS_INFO *) calloc (1, sz);
      owned.push_back (info);
      info->n = (int) rows.size ();
      for (size_t i = 0; i < rows.size (); i++)
	{
	  CLASS_STATS *st = alloc<CLASS_STATS> ();
	  st->heap_num_objects = (INT64) rows[i];
	  info->info[i].self_allocated = 1;
	  info->info[i].stats = st;
	  info->info[i].normal_class = 1;
	}
      QO_NODE_INFO (n) = info;
      g_nodes[spec_id] = n;
      return n;
    }

    /* a column of the node; classes empty = no class statistics (a node of one class, or no histogram anywhere) */
    QO_SEGMENT *column (QO_NODE * head, UINTPTR spec_id, const char *col, INT64 ndv, std::vector<class_col> classes)
    {
      QO_SEGMENT *seg = alloc<QO_SEGMENT> ();
      QO_ATTR_INFO *info = alloc<QO_ATTR_INFO> ();
      info->ndv = ndv;
      info->cum_stats.is_indexed = false;
      info->class_stats = NULL;
      if (!classes.empty ())
	{
	  info->class_stats = alloc<QO_ATTR_CLASS_STATS> (classes.size ());
	  for (size_t i = 0; i < classes.size (); i++)
	    {
	      info->class_stats[i].histogram = classes[i].hist ? &classes[i].hist->blob : NULL;
	      info->class_stats[i].null_frequency = classes[i].null_frequency;
	      info->class_stats[i].ndv = classes[i].ndv;
	    }
	}
      QO_SEG_INFO (seg) = info;
      QO_SEG_HEAD (seg) = head;
      g_segs[std::make_pair (spec_id, std::string (col))] = seg;
      return seg;
    }

    /* a name in a term, annotated as set_seg_node () leaves it */
    PT_NODE *name (UINTPTR spec_id, const char *col, fake_histogram * h, double null_frequency)
    {
      PT_NODE *n = alloc<PT_NODE> ();
      n->node_type = PT_NAME;
      n->info.name.spec_id = spec_id;
      n->info.name.original = col;
      n->info.name.histogram = h ? &h->blob : NULL;
      n->info.name.null_frequency = null_frequency;
      return n;
    }

    PT_NODE *ival (int v)
    {
      PT_NODE *n = alloc<PT_NODE> ();
      n->node_type = PT_VALUE;
      n->type_enum = PT_TYPE_INTEGER;
      n->info.value.db_value.data.i = v;
      return n;
    }

    PT_NODE *expr (PT_OP_TYPE op, PT_NODE * a1, PT_NODE * a2)
    {
      PT_NODE *n = alloc<PT_NODE> ();
      n->node_type = PT_EXPR;
      n->info.expr.op = op;
      n->info.expr.arg1 = a1;
      n->info.expr.arg2 = a2;
      return n;
    }
  };

  const double EPS = 1e-12;

  /* scenario 4 of shell TC cbrd_28311: p 100,000 rows, c = 0..999 x 100; ch the same plus 90,000 rows of c = 7,
   * statistics gathered on ch after the skew */
  struct hierarchy_p
  {
    scene &s;
    QO_NODE *node;
    QO_SEGMENT *seg;
    fake_histogram *h_p, *h_ch;

    hierarchy_p (scene & sc):s (sc)
    {
      h_p = s.hist ({{7, 0.001}, {8, 0.001}}, 0.001);
      h_ch = s.hist ({{7, 90100.0 / 190000.0}, {8, 100.0 / 190000.0}}, 100.0 / 190000.0);
      node = s.node (1, {100000.0, 190000.0});
      seg = s.column (node, 1, "c", 2000, {{h_p, 0.0, 1000}, {h_ch, 0.0, 1000}});
    }
  };
}

TEST_CASE ("one class: priced by the column's own histogram, as develop", "[contract]")
{
  scene s;
  fake_histogram *h = s.hist ({{5, 0.2}});
  QO_NODE *t = s.node (1, {1000.0});
  s.column (t, 1, "a", 50, {});

  /* histogram 0.2 of the non-NULL rows, 10% NULL: develop's 0.2 * (1 - 0.1) */
  PT_NODE *a = s.name (1, "a", h, 0.1);
  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, a, s.ival (5)));
  CHECK (std::fabs (sel - 0.18) < EPS);
  REQUIRE (g_probes.size () == 1);
  CHECK (g_probes[0].histogram == &h->blob);

  /* the same with no hierarchy in the query at all */
  s.env->has_class_stats = false;
  g_probes.clear ();
  sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, a, s.ival (5)));
  CHECK (std::fabs (sel - 0.18) < EPS);
  CHECK (g_probes.size () == 1);

  /* no histogram: 1 / NDV, no NULL correction (unknown) */
  PT_NODE *b = s.name (1, "a", NULL, -1.0);
  sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, b, s.ival (5)));
  CHECK (std::fabs (sel - 1.0 / 50.0) < EPS);
}

TEST_CASE ("two classes, the skew in one: rows of each class weigh its histogram (cbrd_28311 scenario 4)",
	   "[contract]")
{
  scene s;
  hierarchy_p p (s);
  PT_NODE *c = s.name (1, "c", NULL, 0.0);

  double sel7 = qo_expr_selectivity (s.env, s.expr (PT_EQ, c, s.ival (7)));
  CHECK (std::fabs (sel7 - 90200.0 / 290000.0) < EPS);
  /* once per class, each with its own histogram */
  REQUIRE (g_probes.size () == 2);
  CHECK (g_probes[0].histogram == &p.h_p->blob);
  CHECK (g_probes[1].histogram == &p.h_ch->blob);

  double sel8 = qo_expr_selectivity (s.env, s.expr (PT_EQ, c, s.ival (8)));
  CHECK (std::fabs (sel8 - 200.0 / 290000.0) < EPS);

  /* the name and the segment are as they were */
  CHECK (c->info.name.histogram == NULL);
  CHECK (c->info.name.null_frequency == 0.0);
  CHECK (QO_SEG_INFO (p.seg)->ndv == 2000);

  /* NOT and OR price each disjunct by the classes too */
  double ne = qo_expr_selectivity (s.env, s.expr (PT_NE, c, s.ival (7)));
  CHECK (std::fabs (ne - (1.0 - 90200.0 / 290000.0)) < EPS);
  PT_NODE *or_term = s.expr (PT_EQ, c, s.ival (7));
  or_term->or_next = s.expr (PT_EQ, c, s.ival (8));
  double or_sel = qo_expr_selectivity (s.env, or_term);
  CHECK (std::fabs (or_sel - (sel7 + sel8 - sel7 * sel8)) < EPS);
}

TEST_CASE ("PR body B-5 example: parent 50 rows a 0..9, child 500 rows a 1000..", "[contract]")
{
  scene s;
  /* a = 3: 5 of the parent's 50 rows; the child's histogram never saw 3 and gives its floor 1 / total_rows */
  fake_histogram *parent = s.hist ({{3, 0.1}});
  fake_histogram *child = s.hist ({{3, 1.0 / 500.0}});
  QO_NODE *n = s.node (1, {50.0, 500.0});
  s.column (n, 1, "a", 110, {{parent, 0.0, 10}, {child, 0.0, 100}});

  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (1, "a", NULL, 0.0), s.ival (3)));
  /* 5 rows of the parent plus the child's one-row floor: 6 / 550 (develop: 0.002, the child's histogram alone;
   * the PR before this fix: 1 / 110, the NDV of both) */
  CHECK (std::fabs (sel - 6.0 / 550.0) < EPS);
}

TEST_CASE ("a class without a histogram is priced by its own NDV", "[contract]")
{
  scene s;
  fake_histogram *parent = s.hist ({{3, 0.1}});
  QO_NODE *n = s.node (1, {50.0, 500.0});
  QO_SEGMENT *seg = s.column (n, 1, "a", 110, {{parent, 0.0, 10}, {NULL, -1.0, 100}});
  PT_NODE *a = s.name (1, "a", NULL, -1.0);

  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, a, s.ival (3)));
  /* parent 50 * 0.1, child 500 * 1 / 100 (its NDV, not the 110 of both) */
  CHECK (std::fabs (sel - (5.0 + 5.0) / 550.0) < EPS);
  CHECK (QO_SEG_INFO (seg)->ndv == 110);

  /* a class whose statistics have no NDV of the column: the column's NDV */
  s.column (n, 1, "b", 110, {{parent, 0.0, 10}, {NULL, -1.0, 0}});
  sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (1, "b", NULL, -1.0), s.ival (3)));
  CHECK (std::fabs (sel - (5.0 + 500.0 / 110.0) / 550.0) < EPS);
}

TEST_CASE ("rows: no row in any class weighs the classes the same; a class without rows weighs nothing",
	   "[contract]")
{
  scene s;
  fake_histogram *h1 = s.hist ({{3, 0.1}});
  fake_histogram *h2 = s.hist ({{3, 0.002}});
  QO_NODE *n = s.node (1, {0.0, 0.0});
  s.column (n, 1, "a", 110, {{h1, 0.0, 10}, {h2, 0.0, 100}});

  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (1, "a", NULL, 0.0), s.ival (3)));
  CHECK (std::fabs (sel - (0.1 + 0.002) / 2.0) < EPS);
  CHECK (std::isfinite (sel));

  QO_NODE *m = s.node (2, {0.0, 500.0});
  fake_histogram *h3 = s.hist ({{3, 0.9}});
  s.column (m, 2, "a", 110, {{h3, 0.0, 10}, {h2, 0.0, 100}});
  sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (2, "a", NULL, 0.0), s.ival (3)));
  CHECK (std::fabs (sel - 0.002) < EPS);
}

TEST_CASE ("NULL fraction: each class's own, for the NULL correction and for IS NULL", "[contract]")
{
  scene s;
  fake_histogram *ha = s.hist ({{1, 0.2}});
  fake_histogram *hb = s.hist ({{1, 0.2}});
  QO_NODE *n = s.node (1, {100.0, 300.0});
  s.column (n, 1, "a", 20, {{ha, 0.5, 10}, {hb, 0.0, 10}});
  /* the column carries the NULL fraction of all the rows (qo_get_attr_class_stats ()): (50 + 0) / 400 */
  PT_NODE *a = s.name (1, "a", NULL, 0.125);

  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, a, s.ival (1)));
  /* A: 0.2 * (1 - 0.5) of 100 rows, B: 0.2 of 300 rows */
  CHECK (std::fabs (sel - (100.0 * 0.1 + 300.0 * 0.2) / 400.0) < EPS);
  REQUIRE (g_probes.size () == 2);
  CHECK (g_probes[0].null_frequency == 0.5);
  CHECK (g_probes[1].null_frequency == 0.0);
  CHECK (a->info.name.null_frequency == 0.125);

  PT_NODE *is_null = s.expr (PT_IS_NULL, a, NULL);
  sel = qo_expr_selectivity (s.env, is_null);
  CHECK (std::fabs (sel - 50.0 / 400.0) < EPS);

  /* a class with a histogram but no NULL fraction known: the default for that class */
  QO_NODE *m = s.node (2, {100.0, 300.0});
  s.column (m, 2, "a", 20, {{ha, 0.5, 10}, {hb, -1.0, 10}});
  sel = qo_expr_selectivity (s.env, s.expr (PT_IS_NULL, s.name (2, "a", NULL, -1.0), NULL));
  CHECK (std::fabs (sel - (100.0 * 0.5 + 300.0 * DEFAULT_NULL_SELECTIVITY) / 400.0) < EPS);
}

TEST_CASE ("join: a hierarchy and a plain table, each class of the hierarchy against the table", "[contract]")
{
  scene s;
  fake_histogram *ha = s.hist ({});
  fake_histogram *hb = s.hist ({});
  fake_histogram *ht = s.hist ({});
  QO_NODE *p = s.node (1, {100.0, 300.0});
  s.column (p, 1, "x", 20, {{ha, 0.0, 10}, {hb, 0.0, 10}});
  QO_NODE *t = s.node (2, {1000.0});
  s.column (t, 2, "x", 50, {});
  g_join_sel[std::make_pair (&ha->blob, &ht->blob)] = 0.01;
  g_join_sel[std::make_pair (&hb->blob, &ht->blob)] = 0.002;
  g_join_sel[std::make_pair (&ht->blob, &ha->blob)] = 0.01;
  g_join_sel[std::make_pair (&ht->blob, &hb->blob)] = 0.002;

  const double want = (100.0 * 0.01 + 300.0 * 0.002) / 400.0;
  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (1, "x", NULL, 0.0), s.name (2, "x", ht, 0.0)));
  CHECK (std::fabs (sel - want) < EPS);
  /* the hierarchy on the right */
  sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (2, "x", ht, 0.0), s.name (1, "x", NULL, 0.0)));
  CHECK (std::fabs (sel - want) < EPS);
}

TEST_CASE ("join: two hierarchies, every pair of their classes weighed by the rows of both", "[contract]")
{
  scene s;
  fake_histogram *ha = s.hist ({}), *hb = s.hist ({}), *hc = s.hist ({}), *hd = s.hist ({});
  QO_NODE *p = s.node (1, {100.0, 300.0});
  s.column (p, 1, "x", 20, {{ha, 0.0, 10}, {hb, 0.0, 10}});
  QO_NODE *q = s.node (2, {10.0, 30.0});
  s.column (q, 2, "y", 20, {{hc, 0.0, 10}, {hd, 0.0, 10}});
  g_join_sel[std::make_pair (&ha->blob, &hc->blob)] = 0.1;
  g_join_sel[std::make_pair (&ha->blob, &hd->blob)] = 0.2;
  g_join_sel[std::make_pair (&hb->blob, &hc->blob)] = 0.3;
  g_join_sel[std::make_pair (&hb->blob, &hd->blob)] = 0.4;

  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (1, "x", NULL, 0.0), s.name (2, "y", NULL, 0.0)));
  double want = (100.0 * 10.0 * 0.1 + 100.0 * 30.0 * 0.2 + 300.0 * 10.0 * 0.3 + 300.0 * 30.0 * 0.4) / (400.0 * 40.0);
  CHECK (std::fabs (sel - want) < EPS);
  CHECK (g_probes.size () == 4);
}

TEST_CASE ("two columns of one hierarchy are read from the same row, so from the same class", "[contract]")
{
  scene s;
  fake_histogram *hax = s.hist ({}), *hbx = s.hist ({}), *hay = s.hist ({}), *hby = s.hist ({});
  QO_NODE *p = s.node (1, {100.0, 300.0});
  s.column (p, 1, "x", 20, {{hax, 0.0, 10}, {hbx, 0.0, 10}});
  s.column (p, 1, "y", 20, {{hay, 0.0, 10}, {hby, 0.0, 10}});
  g_join_sel[std::make_pair (&hax->blob, &hay->blob)] = 0.5;
  g_join_sel[std::make_pair (&hbx->blob, &hby->blob)] = 0.1;
  /* pairs across classes would be wrong: a row of A has x and y of A */
  g_join_sel[std::make_pair (&hax->blob, &hby->blob)] = 0.9;
  g_join_sel[std::make_pair (&hbx->blob, &hay->blob)] = 0.9;

  double sel = qo_expr_selectivity (s.env, s.expr (PT_EQ, s.name (1, "x", NULL, 0.0), s.name (1, "y", NULL, 0.0)));
  CHECK (std::fabs (sel - (100.0 * 0.5 + 300.0 * 0.1) / 400.0) < EPS);
  REQUIRE (g_probes.size () == 2);
  CHECK (g_probes[0].histogram == &hax->blob);
  CHECK (g_probes[0].rhs_histogram == &hay->blob);
  CHECK (g_probes[1].histogram == &hbx->blob);
  CHECK (g_probes[1].rhs_histogram == &hby->blob);
}
