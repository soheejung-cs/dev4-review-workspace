/*
 * PR#9193 (CBRD-28746) B-5 -- qo_get_attr_info () of src/optimizer/query_graph.c (CS_MODE), reached through hooks.cpp:
 * the statistics of a column that the term selectivity reads (the histogram and NULL fraction the column's name
 * carries, QO_ATTR_INFO.ndv, and on head QO_ATTR_INFO.class_stats).
 *   head ff95ea965: a node of one class -- as develop: the name carries the class's histogram (a copy, matched by
 *                   attribute id) and its NULL fraction. A node of more than one class (FROM ALL c): the name carries
 *                   no histogram and the NULL fraction of all the rows (each class's weighed by its rows, unknown
 *                   when a class with rows has none, the plain mean when no class has a row); class_stats holds
 *                   each class's histogram copy, NULL fraction and NDV (qo_get_attr_class_stats ()) and
 *                   env->has_class_stats is set -- unless no class has a histogram of the column: then no
 *                   class_stats, NULL fraction unknown.
 *   base e6d2c2975 (the PR before this fix): one class as develop; more than one: no histogram, NULL fraction -1.
 *   develop d0cfb4d37: more than one class: the histogram and NULL fraction of the last class that has statistics.
 * The test compiles on every revision: the new members are read through templates (has_member<>), and the cases
 * that need them fail with "no class_stats on this revision" where they are absent.
 *
 * Real code: the TU (qo_get_attr_info, qo_get_attr_class_stats, qo_free_attr_info).
 * Seam: qo_copy_histogram_value () -- the real one copies the blob into the parser arena (db_get_bit, parser_alloc);
 *   the fake hands out one distinct DB_VALUE per source blob and records (src, prev), so a copy tells which slot it
 *   came from.
 * Fakes (other TUs): sm_att_id () -- the id the scene gave (class mop, name), -1 otherwise; sm_att_type_id () --
 *   DB_TYPE_INTEGER. Not reached: the attribute statistics hold no B+tree statistics (n_btstats 0), so the index
 *   part of qo_get_attr_info () (sm_is_index_visible (), sm_class_constraints ()) is skipped.
 * Structures: calloc'ed QO_ENV, QO_NODE (QO_CLASS_INFO entries: mop token, normal_class, self_allocated CLASS_STATS
 *   with heap_num_objects and ATTR_STATS {id, ndv}, SM_CLASS whose histogram is a HIST_STATS), QO_SEGMENT (head,
 *   name, PT_NAME pt_node).
 */
#include "catch.hpp"
#include "config.h"
#include "parser.h"
#include "optimizer.h"
#include "query_graph.h"
#include "statistics.h"
#include "class_object.h"
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

QO_ATTR_INFO *unitseam_get_attr_info (QO_ENV * env, QO_SEGMENT * seg);
void unitseam_free_attr_info (QO_ENV * env, QO_ATTR_INFO * info);

namespace
{
  std::map<std::pair<MOP, std::string>, int> g_att_ids;
  std::map<DB_VALUE *, DB_VALUE *> g_copies;
  std::vector<std::pair<DB_VALUE *, DB_VALUE *>> g_copy_calls;	/* (src, prev) */

  /* ---- the members of head, read so that the file compiles where they are absent ---- */
  template < typename I, typename = void > struct has_class_stats_member:std::false_type
  {
  };
  template < typename I > struct has_class_stats_member <I,
    std::void_t < decltype (std::declval < I & >().class_stats) >>:std::true_type
  {
  };
  template < typename E, typename = void > struct has_env_flag:std::false_type
  {
  };
  template < typename E > struct has_env_flag <E, std::void_t < decltype (std::declval < E & >().has_class_stats) >>:
    std::true_type
  {
  };

  struct class_view
  {
    bool present;
    DB_VALUE *histogram;
    double null_frequency;
    INT64 ndv;
  };

  template < typename I > bool revision_has_class_stats (I *)
  {
    return has_class_stats_member < I >::value;
  }

  template < typename I > bool kept_class_stats (I * info)
  {
    if constexpr (has_class_stats_member < I >::value)
      {
	return info->class_stats != NULL;
      }
    else
      {
	return false;
      }
  }

  template < typename I > class_view class_stat (I * info, int i)
  {
    if constexpr (has_class_stats_member < I >::value)
      {
	if (info->class_stats != NULL)
	  {
	    return class_view { true, info->class_stats[i].histogram, info->class_stats[i].null_frequency,
	      info->class_stats[i].ndv };
	  }
      }
    return class_view { false, NULL, -1.0, 0 };
  }

  template < typename E > bool env_flag (E * env)
  {
    if constexpr (has_env_flag < E >::value)
      {
	return env->has_class_stats;
      }
    else
      {
	return false;
      }
  }
}

/* ---- seam and fakes ---- */

DB_VALUE *
qo_copy_histogram_value (PARSER_CONTEXT * parser, DB_VALUE * src, DB_VALUE * prev)
{
  (void) parser;
  g_copy_calls.push_back (std::make_pair (src, prev));
  if (src == NULL)
    {
      return NULL;
    }
  auto it = g_copies.find (src);
  if (it != g_copies.end ())
    {
      return it->second;
    }
  DB_VALUE *copy = (DB_VALUE *) calloc (1, sizeof (DB_VALUE));
  g_copies[src] = copy;
  return copy;
}

int
sm_att_id (MOP classop, const char *name)
{
  auto it = g_att_ids.find (std::make_pair (classop, std::string (name)));
  return it == g_att_ids.end ()? -1 : it->second;
}

DB_TYPE
sm_att_type_id (MOP classop, const char *name)
{
  (void) classop;
  (void) name;
  return DB_TYPE_INTEGER;
}

namespace
{
  /* the column "c" in one class */
  struct class_spec
  {
    double rows;
    bool attr_stats;		/* the class's statistics record the column */
    INT64 ndv;
    int attr_id;
    /* histogram slots: (attribute id, null fraction); the column's slot is the one whose id is attr_id */
    std::vector<std::pair<int, double>> slots;
    bool has_histogram;
  };

  struct scene
  {
    QO_ENV *env;
    QO_SEGMENT *seg;
    PT_NODE *name;
    std::vector<void *> owned;
    std::vector<std::vector<DB_VALUE *>> blobs;	/* per class, per slot: the cache-owned blob */
    char tokens[16];

    template < typename T > T * alloc (size_t n = 1)
    {
      T *p = (T *) calloc (n, sizeof (T));
      owned.push_back (p);
      return p;
    }

    scene (std::vector<class_spec> classes, DB_VALUE * prev_annotation = NULL)
    {
      g_att_ids.clear ();
      g_copy_calls.clear ();
      for (auto &c : g_copies)
	{
	  free (c.second);
	}
      g_copies.clear ();

      env = alloc<QO_ENV> ();
      env->parser = alloc<PARSER_CONTEXT> ();
      QO_NODE *node = alloc<QO_NODE> ();
      size_t sz = sizeof (QO_CLASS_INFO) + (classes.size () - 1) * sizeof (QO_CLASS_INFO_ENTRY);
      QO_CLASS_INFO *info = (QO_CLASS_INFO *) calloc (1, sz);
      owned.push_back (info);
      info->n = (int) classes.size ();
      for (size_t i = 0; i < classes.size (); i++)
	{
	  const class_spec & c = classes[i];
	  QO_CLASS_INFO_ENTRY *e = &info->info[i];
	  CLASS_STATS *st = alloc<CLASS_STATS> ();
	  SM_CLASS *smclass = alloc<SM_CLASS> ();

	  e->mop = (MOP) & tokens[i];
	  e->normal_class = 1;
	  e->self_allocated = 1;
	  e->stats = st;
	  e->smclass = smclass;
	  st->heap_num_objects = (INT64) c.rows;
	  g_att_ids[std::make_pair (e->mop, std::string ("c"))] = c.attr_id;
	  if (c.attr_stats)
	    {
	      /* another column first: the search goes by id */
	      st->n_attrs = 2;
	      st->attr_stats = alloc<ATTR_STATS> (2);
	      st->attr_stats[0].id = 99;
	      st->attr_stats[0].ndv = 7;
	      st->attr_stats[1].id = c.attr_id;
	      st->attr_stats[1].ndv = c.ndv;
	    }
	  blobs.push_back ({});
	  if (c.has_histogram)
	    {
	      HIST_STATS *h = alloc<HIST_STATS> ();
	      h->n_attrs = (int) c.slots.size ();
	      h->attr_ids = alloc<int> (c.slots.size ());
	      h->histogram = alloc<DB_VALUE *> (c.slots.size ());
	      h->null_frequency = alloc<double> (c.slots.size ());
	      for (size_t s = 0; s < c.slots.size (); s++)
		{
		  h->attr_ids[s] = c.slots[s].first;
		  h->histogram[s] = alloc<DB_VALUE> ();
		  h->null_frequency[s] = c.slots[s].second;
		  blobs.back ().push_back (h->histogram[s]);
		}
	      smclass->histogram = h;
	    }
	}
      QO_NODE_INFO (node) = info;

      seg = alloc<QO_SEGMENT> ();
      name = alloc<PT_NODE> ();
      name->node_type = PT_NAME;
      name->info.name.original = "c";
      name->info.name.histogram = prev_annotation;
      name->info.name.null_frequency = 0.0;	/* parser_init_node () */
      QO_SEG_PT_NODE (seg) = name;
      QO_SEG_HEAD (seg) = node;
      QO_SEG_NAME (seg) = (char *) "c";
    }

    ~scene ()
    {
      for (void *p : owned)
	{
	  free (p);
	}
    }

    DB_VALUE *copy_of (size_t cls, size_t slot)
    {
      auto it = g_copies.find (blobs[cls][slot]);
      return it == g_copies.end ()? NULL : it->second;
    }
  };

  const double EPS = 1e-12;
}

TEST_CASE ("one class: the name carries the class's histogram, matched by attribute id, as develop", "[contract]")
{
  DB_VALUE prev;
  /* slots in another order than the attribute statistics: id 3 is the second slot */
  scene s ({{1000.0, true, 50, 3, {{5, 0.7}, {3, 0.2}}, true}}, &prev);
  QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

  REQUIRE (info != NULL);
  CHECK (s.name->info.name.histogram == s.copy_of (0, 1));
  CHECK (s.name->info.name.histogram != NULL);
  CHECK (s.name->info.name.null_frequency == 0.2);
  CHECK (info->ndv == 50);
  /* the copy an earlier optimization left is offered for reuse */
  REQUIRE (g_copy_calls.size () == 1);
  CHECK (g_copy_calls[0].second == &prev);
  CHECK_FALSE (kept_class_stats (info));
  CHECK_FALSE (env_flag (s.env));
  unitseam_free_attr_info (s.env, info);
}

TEST_CASE ("one class without a histogram: nothing, NULL fraction unknown", "[contract]")
{
  scene s ({{1000.0, true, 50, 3, {}, false}});
  QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

  CHECK (s.name->info.name.histogram == NULL);
  CHECK (s.name->info.name.null_frequency == -1.0);
  CHECK (info->ndv == 50);
  CHECK_FALSE (kept_class_stats (info));
  unitseam_free_attr_info (s.env, info);
}

TEST_CASE ("two classes with histograms: each class's statistics kept, the NULL fraction of all the rows",
	   "[contract]")
{
  scene s ({{100.0, true, 10, 3, {{3, 0.5}}, true}, {300.0, true, 20, 3, {{8, 0.9}, {3, 0.0}}, true}});
  QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

  /* the name carries no one class's histogram */
  CHECK (s.name->info.name.histogram == NULL);
  CHECK (info->ndv == 30);
  if (!revision_has_class_stats (info))
    {
      FAIL_CHECK ("no class_stats on this revision");
    }
  else
    {
      CHECK (std::fabs (s.name->info.name.null_frequency - (100.0 * 0.5 + 300.0 * 0.0) / 400.0) < EPS);
      REQUIRE (kept_class_stats (info));
      CHECK (env_flag (s.env));
      class_view a = class_stat (info, 0), b = class_stat (info, 1);
      CHECK (a.histogram == s.copy_of (0, 0));
      CHECK (a.histogram != NULL);
      CHECK (a.null_frequency == 0.5);
      CHECK (a.ndv == 10);
      CHECK (b.histogram == s.copy_of (1, 1));
      CHECK (b.histogram != NULL);
      CHECK (b.null_frequency == 0.0);
      CHECK (b.ndv == 20);
    }
  unitseam_free_attr_info (s.env, info);
}

TEST_CASE ("two classes, one without a histogram: kept, that class has none, the NULL fraction unknown",
	   "[contract]")
{
  scene s ({{100.0, true, 10, 3, {{3, 0.5}}, true}, {300.0, true, 20, 3, {}, false}});
  QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

  CHECK (s.name->info.name.histogram == NULL);
  CHECK (s.name->info.name.null_frequency == -1.0);
  if (!revision_has_class_stats (info))
    {
      FAIL_CHECK ("no class_stats on this revision");
    }
  else
    {
      REQUIRE (kept_class_stats (info));
      class_view b = class_stat (info, 1);
      CHECK (b.histogram == NULL);
      CHECK (b.null_frequency == -1.0);
      CHECK (b.ndv == 20);
    }
  unitseam_free_attr_info (s.env, info);
}

TEST_CASE ("two classes, no histogram anywhere: no class statistics, priced by the NDV of both as before",
	   "[contract]")
{
  scene s ({{100.0, true, 10, 3, {}, false}, {300.0, true, 20, 3, {{8, 0.1}}, true}});
  QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

  CHECK (s.name->info.name.histogram == NULL);
  CHECK (s.name->info.name.null_frequency == -1.0);
  CHECK (info->ndv == 30);
  CHECK_FALSE (kept_class_stats (info));
  CHECK_FALSE (env_flag (s.env));
  unitseam_free_attr_info (s.env, info);
}

TEST_CASE ("rows: no row in any class -- the plain mean of the NULL fractions; a class without rows weighs nothing",
	   "[contract]")
{
  {
    scene s ({{0.0, true, 10, 3, {{3, 0.5}}, true}, {0.0, true, 20, 3, {{3, 0.1}}, true}});
    QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

    if (!revision_has_class_stats (info))
      {
	FAIL_CHECK ("no class_stats on this revision");
      }
    else
      {
	CHECK (std::fabs (s.name->info.name.null_frequency - 0.3) < EPS);
      }
    unitseam_free_attr_info (s.env, info);
  }
  {
    /* the empty class has no NULL fraction: it does not make the others' unknown */
    scene s ({{0.0, true, 10, 3, {}, false}, {300.0, true, 20, 3, {{3, 0.1}}, true}});
    QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

    if (!revision_has_class_stats (info))
      {
	FAIL_CHECK ("no class_stats on this revision");
      }
    else
      {
	CHECK (std::fabs (s.name->info.name.null_frequency - 0.1) < EPS);
      }
    unitseam_free_attr_info (s.env, info);
  }
}

TEST_CASE ("a class whose statistics lack the column: no histogram, no NDV for it", "[contract]")
{
  scene s ({{100.0, false, 0, 3, {{3, 0.5}}, true}, {300.0, true, 20, 3, {{3, 0.0}}, true}});
  QO_ATTR_INFO *info = unitseam_get_attr_info (s.env, s.seg);

  CHECK (info->ndv == 20);
  if (!revision_has_class_stats (info))
    {
      FAIL_CHECK ("no class_stats on this revision");
    }
  else
    {
      REQUIRE (kept_class_stats (info));
      class_view a = class_stat (info, 0);
      CHECK (a.histogram == NULL);
      CHECK (a.ndv == 0);
      /* 100 rows of unknown NULL fraction */
      CHECK (s.name->info.name.null_frequency == -1.0);
    }
  unitseam_free_attr_info (s.env, info);
}
