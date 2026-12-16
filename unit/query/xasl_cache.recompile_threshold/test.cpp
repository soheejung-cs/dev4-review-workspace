/*
 * PR#9246 (CBRD-28903) -- the recompile threshold of the XASL cache (src/query/xasl_cache.c, server).
 *
 *   xcache_is_size_changed (compiled, current, min)  change > min + 0.2 * compiled (XCACHE_RT_CHANGE_RATIO)
 *   xcache_check_recompilation_threshold (entry)     once in XCACHE_RT_TIMEDIFF_IN_SEC; pages (min 10) or rows (min 50)
 *                                                    against the sizes recorded at insert; tcard < 0 skipped; a class
 *                                                    without heap skipped; a query with plan variants (bind_dir, or a
 *                                                    variant entry) removed whole; any other entry flagged
 *
 * Fakes: catalog_get_class_info returns the size the case sets per class (the order of related_objects);
 * xcache_invalidate_entries / xcache_entry_set_request_recompile_flag (seams) count calls and keep the argument.
 */
#include "catch.hpp"
#include "xasl_cache.h"
#include "system_catalog.h"
#include "bind_variant.h"
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

/* hooks.cpp, compiled inside xasl_cache.c */
bool unitseam_rt_size_changed (long long compiled, long long current, int min_change);
int unitseam_rt_flag_mark_deleted (void);
int unitseam_rt_timediff (void);
void unitseam_rt_print_query_sha1 (XASL_CACHE_ENTRY * e, char *out45);
bool unitseam_rt_check (XASL_CACHE_ENTRY * e);
void *unitseam_rt_of_query_checker (void);

namespace
{
  struct cur_size
  {
    bool no_heap;
    int pages;
    INT64 rows;
  };
  std::vector<cur_size> g_sizes;
  int g_catalog_calls;
  int g_invalidate_calls;
  std::string g_invalidate_arg;
  void *g_invalidate_check;
  int g_flag_calls;
  bool g_flag_result = true;
}

CLS_INFO *
catalog_get_class_info (THREAD_ENTRY *, OID * class_id, CATALOG_ACCESS_INFO *)
{
  int i = class_id->pageid;	/* the case numbers the classes */
  g_catalog_calls++;
  CLS_INFO *c = (CLS_INFO *) calloc (1, sizeof (CLS_INFO));
  if (g_sizes[i].no_heap)
    {
      c->ci_hfid.vfid.fileid = NULL_FILEID;
      c->ci_hfid.vfid.volid = NULL_VOLID;
      c->ci_hfid.hpgid = NULL_PAGEID;
    }
  else
    {
      c->ci_hfid.vfid.fileid = 100 + i;
      c->ci_hfid.vfid.volid = 0;
      c->ci_hfid.hpgid = 1;
    }
  c->ci_tot_pages = g_sizes[i].pages;
  c->ci_tot_objects = g_sizes[i].rows;
  c->ci_rep_dir.pageid = 1;
  return c;
}

/* the text's hash: FNV-1a spread over the five words -- only equality matters here */
int
SHA1Compute (const unsigned char *d, size_t n, SHA1Hash * h)
{
  unsigned int x = 2166136261u;
  for (size_t i = 0; i < n; i++)
    {
      x = (x ^ d[i]) * 16777619u;
    }
  for (int k = 0; k < 5; k++)
    {
      h->h[k] = x + (unsigned int) k;
    }
  return 0;
}

void
catalog_free_class_info (CLS_INFO * c)
{
  free (c);
}

void
xcache_invalidate_entries (THREAD_ENTRY *, bool (*check) (XASL_CACHE_ENTRY *, const void *), const void *arg)
{
  g_invalidate_calls++;
  g_invalidate_check = (void *) check;
  g_invalidate_arg = (const char *) arg;
}

bool
xcache_entry_set_request_recompile_flag (THREAD_ENTRY *, XASL_CACHE_ENTRY *, bool set_flag)
{
  if (set_flag)
    {
      g_flag_calls++;
    }
  return g_flag_result;
}

namespace
{
  struct entry_spec
  {
    std::vector<int> tcard;	/* pages recorded at insert; < 0 = not checked */
    std::vector<INT64> nrows;	/* rows recorded at insert */
    bool has_dir = false;	/* a base entry whose query has plan variants */
    const char *hash_text = "select * from t where a = ?";
    long long age = 400;	/* seconds since the last check */
  };

  XASL_CACHE_ENTRY *make (const entry_spec & s)
  {
    XASL_CACHE_ENTRY *e = new XASL_CACHE_ENTRY ();
    memset (&e->xasl_id, 0, sizeof (e->xasl_id));
    e->xasl_id.sha1.h[0] = 0x11111111;
    e->sql_info.sql_hash_text = (char *) s.hash_text;
    e->n_related_objects = (int) s.tcard.size ();
    e->related_objects = new XCACHE_RELATED_OBJECT[s.tcard.size ()];
    for (size_t i = 0; i < s.tcard.size (); i++)
      {
	memset (&e->related_objects[i], 0, sizeof (XCACHE_RELATED_OBJECT));
	e->related_objects[i].oid.pageid = (int) i;
	e->related_objects[i].tcard = s.tcard[i];
	e->related_objects[i].nrows = s.nrows[i];
      }
    e->bind_dir = s.has_dir ? (struct xcache_bind_dir *) 0x1 : NULL;	/* only compared with NULL here */
    e->time_last_rt_check = (INT64) time (NULL) - s.age;
    return e;
  }

  void reset (std::vector<cur_size> sizes)
  {
    g_sizes = sizes;
    g_catalog_calls = 0;
    g_invalidate_calls = 0;
    g_invalidate_arg.clear ();
    g_invalidate_check = NULL;
    g_flag_calls = 0;
    g_flag_result = true;
  }
}

TEST_CASE ("T1 size change: strictly more than min + a fifth of the compiled size, either way", "[contract]")
{
  /* rows, min 50 */
  CHECK_FALSE (unitseam_rt_size_changed (1000, 1250, 50));	/* 250 = 50 + 200 */
  CHECK (unitseam_rt_size_changed (1000, 1251, 50));
  CHECK_FALSE (unitseam_rt_size_changed (1000, 750, 50));	/* shrink by 250 */
  CHECK (unitseam_rt_size_changed (1000, 749, 50));
  /* an empty class at compile time: the minimum alone */
  CHECK_FALSE (unitseam_rt_size_changed (0, 50, 50));
  CHECK (unitseam_rt_size_changed (0, 51, 50));
  /* pages, min 10; clients and the server count an empty heap as 1 page */
  CHECK_FALSE (unitseam_rt_size_changed (1, 11, 10));	/* 10 <= 10.2 */
  CHECK (unitseam_rt_size_changed (1, 12, 10));
  /* the old 10,000-page cap is gone: a big class counts at the same ratio */
  CHECK_FALSE (unitseam_rt_size_changed (100000, 120010, 10));
  CHECK (unitseam_rt_size_changed (100000, 120011, 10));
  /* large row counts keep their precision (INT64 -> double) */
  CHECK_FALSE (unitseam_rt_size_changed (1000000000LL, 1200000050LL, 50));
  CHECK (unitseam_rt_size_changed (1000000000LL, 1200000051LL, 50));
}

TEST_CASE ("T2 checked at most once in XCACHE_RT_TIMEDIFF_IN_SEC: a recent check reads no statistics", "[contract]")
{
  REQUIRE (unitseam_rt_timediff () == 360);
  entry_spec s;
  s.tcard = {100};
  s.nrows = {1000};
  s.age = 10;
  reset ({{false, 1000, 100000}});
  XASL_CACHE_ENTRY *e = make (s);
  CHECK_FALSE (unitseam_rt_check (e));
  CHECK (g_catalog_calls == 0);
  CHECK (g_flag_calls == 0);
  CHECK (g_invalidate_calls == 0);
}

TEST_CASE ("T3 within the threshold on pages and rows: nothing happens, the check time moves", "[contract]")
{
  entry_spec s;
  s.tcard = {100, 50};
  s.nrows = {10000, 5000};
  reset ({{false, 120, 12000}, {false, 60, 6000}});
  XASL_CACHE_ENTRY *e = make (s);
  INT64 before = e->time_last_rt_check;
  CHECK_FALSE (unitseam_rt_check (e));
  CHECK (g_catalog_calls == 2);
  CHECK (g_flag_calls == 0);
  CHECK (g_invalidate_calls == 0);
  CHECK (e->time_last_rt_check > before);
}

TEST_CASE ("T4 rows over the threshold with the pages unchanged (deleted rows): a query without variants is flagged",
	   "[contract]")
{
  entry_spec s;
  s.tcard = {100};
  s.nrows = {10000};
  reset ({{false, 100, 4000}});
  XASL_CACHE_ENTRY *e = make (s);
  CHECK (unitseam_rt_check (e));
  CHECK (g_flag_calls == 1);
  CHECK (g_invalidate_calls == 0);
}

TEST_CASE ("T5 pages over the threshold, rows not: flagged", "[contract]")
{
  entry_spec s;
  s.tcard = {100};
  s.nrows = {10000};
  reset ({{false, 131, 10000}});
  XASL_CACHE_ENTRY *e = make (s);
  CHECK (unitseam_rt_check (e));
  CHECK (g_flag_calls == 1);
}

TEST_CASE ("T6 tcard < 0 (serial, no tcard) and a class without heap are skipped", "[contract]")
{
  entry_spec s;
  s.tcard = {XASL_SERIAL_OID_TCARD, XASL_CLASS_NO_TCARD, 100};
  s.nrows = {0, 0, 10000};
  reset ({{false, 99999, 9999999}, {false, 99999, 9999999}, {true, 0, 0}});
  XASL_CACHE_ENTRY *e = make (s);
  CHECK_FALSE (unitseam_rt_check (e));
  CHECK (g_catalog_calls == 1);	/* only the third, which has no heap now */
  CHECK (g_flag_calls == 0);
}

TEST_CASE ("T7 a base entry with plan variants over the threshold: the whole query is removed, not flagged",
	   "[contract]")
{
  entry_spec s;
  s.tcard = {100};
  s.nrows = {10000};
  s.has_dir = true;
  reset ({{false, 100, 20000}});
  XASL_CACHE_ENTRY *e = make (s);
  char sha1[45];
  unitseam_rt_print_query_sha1 (e, sha1);
  CHECK (unitseam_rt_check (e));
  CHECK (g_invalidate_calls == 1);
  CHECK (g_invalidate_check == unitseam_rt_of_query_checker ());
  CHECK (g_invalidate_arg == std::string (sha1));
  CHECK (g_flag_calls == 0);
}

TEST_CASE ("T8 a variant entry (key in its hash text, no bind_dir) over the threshold: the query of the base is removed",
	   "[contract]")
{
  entry_spec s;
  s.tcard = {100};
  s.nrows = {10000};
  s.hash_text = "select * from t where a = ?" BIND_VARIANT_KEY_HEAD "1765000000.000001 #2" BIND_VARIANT_KEY_TAIL;
  reset ({{false, 100, 20000}});
  XASL_CACHE_ENTRY *e = make (s);
  char sha1_entry[45], sha1_query[45];
  sprintf (sha1_entry, "%08x %08x %08x %08x %08x", SHA1_AS_ARGS (&e->xasl_id.sha1));
  unitseam_rt_print_query_sha1 (e, sha1_query);
  REQUIRE (std::string (sha1_entry) != std::string (sha1_query));	/* the sha1 of the text without the key */
  CHECK (unitseam_rt_check (e));
  CHECK (g_invalidate_calls == 1);
  CHECK (g_invalidate_arg == std::string (sha1_query));
  CHECK (g_flag_calls == 0);
}

TEST_CASE ("T9 an entry somebody removed meanwhile: no second removal, reported as recompile", "[contract]")
{
  entry_spec s;
  s.tcard = {100};
  s.nrows = {10000};
  s.has_dir = true;
  reset ({{false, 100, 20000}});
  XASL_CACHE_ENTRY *e = make (s);
  e->xasl_id.cache_flag = unitseam_rt_flag_mark_deleted ();
  CHECK (unitseam_rt_check (e));
  CHECK (g_invalidate_calls == 0);
  CHECK (g_flag_calls == 0);
}

TEST_CASE ("T10 the first class over the threshold decides: later classes are not read", "[contract]")
{
  entry_spec s;
  s.tcard = {100, 100};
  s.nrows = {10000, 10000};
  reset ({{false, 100, 20000}, {false, 100, 10000}});
  XASL_CACHE_ENTRY *e = make (s);
  CHECK (unitseam_rt_check (e));
  CHECK (g_catalog_calls == 1);
  CHECK (g_flag_calls == 1);
}

TEST_CASE ("T11 a query without variants whose flag cannot be set (already requested): false", "[contract]")
{
  entry_spec s;
  s.tcard = {100};
  s.nrows = {10000};
  reset ({{false, 100, 20000}});
  g_flag_result = false;
  XASL_CACHE_ENTRY *e = make (s);
  CHECK_FALSE (unitseam_rt_check (e));
  CHECK (g_flag_calls == 1);
}
