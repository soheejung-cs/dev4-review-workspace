/*
 * PR#9224 (CBRD-28902) -- the sha1 a query's base entry and its bind-value plan variants share, and the removal of a
 * whole query by the sha1 of any of its entries (src/query/xasl_cache.c, server; `cubrid plandump -s` ->
 * xqmgr_drop_query_plans_by_sha1 -> xcache_remove_by_sha1).
 *
 * A variant's hash text is the query's text, then the variant key (do_append_bind_variant_key: BIND_VARIANT_KEY_FORMAT,
 * db_vdb.c db_bind_variant_key), then the share key if the query has one (do_append_share_key: SHARE_KEY_HEAD,
 * " <view>:<pos>,..." per group, "]"). The base entry's hash text is the query's text then its share key, so the
 * variant's text without the key is the base's text.
 *
 *   Q*  xcache_entry_print_query_sha1 (entry, out)  sha1 of the hash text without the last variant key, when only the
 *       share key (without a quote) follows it; else the entry's own xasl_id.sha1
 *   I*  xcache_entry_is_of_query_sha1 (entry, arg)  strncmp (query sha1, arg, 44) == 0
 *   R*  xcache_remove_by_sha1 (sha1)               find an entry whose own sha1 is the argument; invalidate every entry
 *       whose query sha1 is that entry's query sha1 (or the argument when none is found)
 *
 * SHA1Compute is the real one (src/base/sha1.c, suite.json extra); Q0 pins it to the FIPS 180-1 vector "abc".
 * Fakes: xcache_invalidate_entries (seam) applies the check it is given to every entry of the fake map and records
 * the ones it would remove (the real one marks them deleted and erases them); the hash-map iterator walks the array
 * the case sets (hooks.cpp, iter_seam.h). prm_Def: zeroes (xasl_cache_logging off).
 *
 * At the base (6c2db3e6a) the two new functions do not exist: the Q and I cases fail with "absent"; the R cases run the base's
 * xcache_remove_by_sha1 (its own sha1 only).
 */
#include "catch.hpp"
#include "xasl_cache.h"
#include "bind_variant.h"
#include "sha1.h"
#include "system_parameter.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

#ifndef BIND_VARIANT_KEY_FORMAT
/* the base writes the same text inline (db_vdb.c db_bind_variant_key, 6c2db3e6a) */
#define BIND_VARIANT_KEY_HEAD " /* bind variant "
#define BIND_VARIANT_KEY_TAIL " */"
#define BIND_VARIANT_KEY_FORMAT BIND_VARIANT_KEY_HEAD "%d.%06d #%d" BIND_VARIANT_KEY_TAIL
#endif
#ifndef SHARE_KEY_HEAD
#define SHARE_KEY_HEAD " [share"
#endif

/* hooks.cpp, compiled inside xasl_cache.c */
void unitseam_qs_set_entries (XASL_CACHE_ENTRY ** entries, int n);
void unitseam_qs_iter_counts (int *made, int *calls, int *nulls);
void unitseam_qs_enable (bool on);
bool unitseam_qs_related (XASL_CACHE_ENTRY * e, const char *sha1);
void *unitseam_qs_related_fn (void);
bool unitseam_qs_print (XASL_CACHE_ENTRY * e, char *out45);
int unitseam_qs_is_of (XASL_CACHE_ENTRY * e, const char *sha1);

SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };

namespace
{
  std::vector<XASL_CACHE_ENTRY *> g_map;	/* the fake hash map */
  int g_inv_calls;
  void *g_inv_check;
  std::string g_inv_arg;
  std::vector<XASL_CACHE_ENTRY *> g_removed;
}

/* seam: the real one walks the hash map with the same iterator, marks every entry the check takes as deleted and
 * erases it (xasl_cache.c xcache_invalidate_entries). Here: apply the check to every entry, record the taken ones. */
void
xcache_invalidate_entries (THREAD_ENTRY *, bool (*check) (XASL_CACHE_ENTRY *, const void *), const void *arg)
{
  g_inv_calls++;
  g_inv_check = (void *) check;
  g_inv_arg = arg != NULL ? (const char *) arg : "(null)";
  for (XASL_CACHE_ENTRY * e:g_map)
    {
      if (check == NULL || check (e, arg))
	{
	  g_removed.push_back (e);
	}
    }
}

namespace
{
  std::string hex (const SHA1Hash & h)
  {
    char b[64];
    snprintf (b, sizeof (b), "%08x %08x %08x %08x %08x", h.h[0], h.h[1], h.h[2], h.h[3], h.h[4]);
    return b;
  }

  SHA1Hash sha1_of (const std::string & s)
  {
    SHA1Hash h;
    REQUIRE (SHA1Compute ((const unsigned char *) s.data (), s.size (), &h) == NO_ERROR);
    return h;
  }

  std::string sha1s (const std::string & s)
  {
    return hex (sha1_of (s));
  }

  std::string vkey (int sec, int usec, int variant)
  {
    char b[128];
    snprintf (b, sizeof (b), BIND_VARIANT_KEY_FORMAT, sec, usec, variant);
    return b;
  }

  /* an entry as xcache_insert leaves it, for what these functions read: the hash text and the sha1 the client
   * computed of it (or a given one) */
  struct entry
  {
    std::string text;
    XASL_CACHE_ENTRY *e;
    explicit entry (const std::string & t, bool null_text = false)
      : text (t)
    {
      e = (XASL_CACHE_ENTRY *) calloc (1, sizeof (XASL_CACHE_ENTRY));
      e->sql_info.sql_hash_text = null_text ? NULL : (char *) text.c_str ();
      e->xasl_id.sha1 = sha1_of (t);
      e->list_ht_no = -1;
    }
    void own (unsigned a, unsigned b, unsigned c, unsigned d, unsigned f)
    {
      e->xasl_id.sha1.h[0] = a;
      e->xasl_id.sha1.h[1] = b;
      e->xasl_id.sha1.h[2] = c;
      e->xasl_id.sha1.h[3] = d;
      e->xasl_id.sha1.h[4] = f;
    }
    std::string own_sha1 () const
    {
      return hex (e->xasl_id.sha1);
    }
    std::string query_sha1 () const
    {
      char b[64];
      memset (b, 'X', sizeof (b));
      REQUIRE (unitseam_qs_print (e, b));	/* false = xcache_entry_print_query_sha1 absent at this revision */
      CHECK (b[44] == '\0');
      CHECK (strlen (b) == 44);
      return b;
    }
    ~entry ()
    {
      free (e);
    }
    entry (const entry &) = delete;
    entry & operator= (const entry &) = delete;
  };

  const std::string Q = "select * from t where a=?:0 ";	/* a query text, the alias_print form */
  const int SEC = 1765432100;
  const int USEC = 123456;

  void reset_map (std::vector<entry *> v)
  {
    g_map.clear ();
    for (entry * x:v)
      {
	g_map.push_back (x->e);
      }
    unitseam_qs_set_entries (g_map.data (), (int) g_map.size ());
    g_inv_calls = 0;
    g_inv_check = NULL;
    g_inv_arg.clear ();
    g_removed.clear ();
    unitseam_qs_enable (true);
  }

  bool removed (const entry & x)
  {
    return std::find (g_removed.begin (), g_removed.end (), x.e) != g_removed.end ();
  }
}

/* ================================================================ Q: xcache_entry_print_query_sha1 */

TEST_CASE ("Q0 the real SHA1Compute (FIPS 180-1 'abc'): a variant of the query 'abc' prints the sha1 of 'abc'",
	   "[contract]")
{
  CHECK (sha1s ("abc") == "a9993e36 4706816a ba3e2571 7850c26c 9cd0d89d");
  entry v ("abc" + vkey (SEC, USEC, 1));
  CHECK (v.query_sha1 () == "a9993e36 4706816a ba3e2571 7850c26c 9cd0d89d");
  CHECK (v.own_sha1 () != v.query_sha1 ());
}

TEST_CASE ("Q-a a variant key at the end: the sha1 of the text without the key (= the base entry's sha1)", "[contract]")
{
  entry base (Q);
  entry v1 (Q + vkey (SEC, USEC, 1));
  entry v7 (Q + vkey (SEC, 7, 12));
  entry v_old_gen (Q + vkey (SEC - 3600, 999999, 3));	/* another generation: another creation time in the key */
  CHECK (v1.query_sha1 () == sha1s (Q));
  CHECK (v1.query_sha1 () == base.own_sha1 ());
  CHECK (v7.query_sha1 () == base.own_sha1 ());
  CHECK (v_old_gen.query_sha1 () == base.own_sha1 ());
  CHECK (v1.own_sha1 () != base.own_sha1 ());
  /* the base entry: no key, its own sha1 */
  CHECK (base.query_sha1 () == base.own_sha1 ());
}

TEST_CASE ("Q-b a variant key, then the share key: the sha1 of the text without the key only (= the base's text "
	   "with its share key)", "[contract]")
{
  const std::string share = SHARE_KEY_HEAD " dba.v1:1,2 dba.v2:3]";
  entry base (Q + share);
  entry v (Q + vkey (SEC, USEC, 2) + share);
  CHECK (v.query_sha1 () == sha1s (Q + share));
  CHECK (v.query_sha1 () == base.own_sha1 ());
  CHECK (v.query_sha1 () != sha1s (Q));
}

TEST_CASE ("Q-c no variant key in the text: the entry's own xasl_id.sha1 (not recomputed from the text)", "[contract]")
{
  entry e (Q + SHARE_KEY_HEAD " dba.v1:1]");
  e.own (0x01020304, 0x05060708, 0x090a0b0c, 0x0d0e0f10, 0x11121314);
  CHECK (e.query_sha1 () == "01020304 05060708 090a0b0c 0d0e0f10 11121314");
}

TEST_CASE ("Q-d a key-like text in a string of the query, a closing quote after it: the entry's own sha1",
	   "[contract]")
{
  /* the string ends the query: the quote right after the key-like text */
  entry d1 ("select * from t where s=' /* bind variant 1.000001 #1 */'");
  d1.own (0xd1, 0xd1, 0xd1, 0xd1, 0xd1);
  CHECK (d1.query_sha1 () == d1.own_sha1 ());
  /* more of the query after the string */
  entry d2 ("select * from t where s=' /* bind variant 1.000001 #1 */' and a=?:0 ");
  d2.own (0xd2, 0xd2, 0xd2, 0xd2, 0xd2);
  CHECK (d2.query_sha1 () == d2.own_sha1 ());
  /* the string goes on with what looks like the start of a share key: the quote after it tells */
  entry d3 ("select * from t where s=' /* bind variant 1.000001 #1 */ [share v:1]'");
  d3.own (0xd3, 0xd3, 0xd3, 0xd3, 0xd3);
  CHECK (d3.query_sha1 () == d3.own_sha1 ());
  /* ... and the query has a share key of its own after the string */
  entry d4 ("select * from t where s=' /* bind variant 1.000001 #1 */ [share v:1]'" SHARE_KEY_HEAD " dba.v:1]");
  d4.own (0xd4, 0xd4, 0xd4, 0xd4, 0xd4);
  CHECK (d4.query_sha1 () == d4.own_sha1 ());
}

TEST_CASE ("Q-e a key-like text in a string and the real key at the end: only the last (real) key is taken out",
	   "[contract]")
{
  const std::string q = "select * from t where s=' /* bind variant 1.000001 #1 */' and a=?:0 ";
  entry v (q + vkey (SEC, USEC, 4));
  CHECK (v.query_sha1 () == sha1s (q));
  const std::string share = SHARE_KEY_HEAD " dba.v1:2]";
  entry vs (q + vkey (SEC, USEC, 4) + share);
  CHECK (vs.query_sha1 () == sha1s (q + share));
}

TEST_CASE ("Q-f no hash text (NULL): the entry's own sha1", "[contract]")
{
  entry e ("unused", true);
  e.own (0xf0, 0xf1, 0xf2, 0xf3, 0xf4);
  CHECK (e.query_sha1 () == "000000f0 000000f1 000000f2 000000f3 000000f4");
}

TEST_CASE ("Q-g the key head without its tail ' */': the entry's own sha1", "[contract]")
{
  entry g1 (Q + BIND_VARIANT_KEY_HEAD "1765432100.123456 #2");
  g1.own (0x91, 0x91, 0x91, 0x91, 0x91);
  CHECK (g1.query_sha1 () == g1.own_sha1 ());
  /* the head at the very end */
  entry g2 (Q + BIND_VARIANT_KEY_HEAD);
  g2.own (0x92, 0x92, 0x92, 0x92, 0x92);
  CHECK (g2.query_sha1 () == g2.own_sha1 ());
}

TEST_CASE ("Q-x a key followed by text that is not a share key: the entry's own sha1", "[contract]")
{
  entry x (Q + vkey (SEC, USEC, 1) + " and b=1");
  x.own (0xee, 0xee, 0xee, 0xee, 0xee);
  CHECK (x.query_sha1 () == x.own_sha1 ());
}

TEST_CASE ("PR9224 Q-h (current behavior): a variant whose share key has a quote (a view named v'1) is not tied to "
	   "its query -- its own sha1", "[defect]")
{
  /* do_append_share_key writes sm_get_ch_name of the view; a delimited identifier ("v'1", [v'1]) may hold a quote
   * (csql_lexer.l DELIMITED_ID_NAME [^"\n]+, sm_check_name only rejects NULL/empty) */
  const std::string share = SHARE_KEY_HEAD " dba.v'1:1]";
  entry base (Q + share);
  entry v (Q + vkey (SEC, USEC, 1) + share);
  CHECK (v.query_sha1 () == v.own_sha1 ());	/* PASS = the variant is not seen as one of the query */
  CHECK (v.query_sha1 () != base.own_sha1 ());
}

/* ================================================================ I: xcache_entry_is_of_query_sha1 */

TEST_CASE ("I1 is-of-query: base and variants of the query (every generation) yes, another query no", "[contract]")
{
  entry base (Q);
  entry v1 (Q + vkey (SEC, USEC, 1));
  entry v_old (Q + vkey (SEC - 10, 0, 2));
  entry other ("select * from u where a=?:0 ");
  entry other_v ("select * from u where a=?:0 " + vkey (SEC, USEC, 1));
  const std::string q = base.own_sha1 ();
  CHECK (unitseam_qs_is_of (base.e, q.c_str ()) == 1);
  CHECK (unitseam_qs_is_of (v1.e, q.c_str ()) == 1);
  CHECK (unitseam_qs_is_of (v_old.e, q.c_str ()) == 1);
  CHECK (unitseam_qs_is_of (other.e, q.c_str ()) == 0);
  CHECK (unitseam_qs_is_of (other_v.e, q.c_str ()) == 0);
  /* a variant's own sha1 is no query's sha1 */
  CHECK (unitseam_qs_is_of (v1.e, v1.own_sha1 ().c_str ()) == 0);
}

TEST_CASE ("I2 (current behavior) argument length: shorter than 44 never matches, longer matches on its first 44 "
	   "-- the same as the own-sha1 check (is_related_to_sha1)", "[contract]")
{
  entry base (Q);
  entry v (Q + vkey (SEC, USEC, 1));
  const std::string q = base.own_sha1 ();
  REQUIRE (q.size () == 44);
  const std::string shorter = q.substr (0, 43);
  const std::string first_word = q.substr (0, 8);
  const std::string longer = q + " trailing";
  const std::string longer_nospace = q + "ff";
  CHECK (unitseam_qs_is_of (v.e, shorter.c_str ()) == 0);
  CHECK (unitseam_qs_is_of (v.e, first_word.c_str ()) == 0);
  CHECK (unitseam_qs_is_of (v.e, "") == 0);
  CHECK (unitseam_qs_is_of (v.e, longer.c_str ()) == 1);
  CHECK (unitseam_qs_is_of (v.e, longer_nospace.c_str ()) == 1);
  /* the own-sha1 check reads the argument the same way */
  CHECK (unitseam_qs_related (base.e, shorter.c_str ()) == false);
  CHECK (unitseam_qs_related (base.e, longer.c_str ()) == true);
  CHECK (unitseam_qs_related (base.e, q.c_str ()) == true);
  /* upper-case hex is another string */
  std::string upper = q;
  std::transform (upper.begin (), upper.end (), upper.begin (),::toupper);
  if (upper != q)
    {
      CHECK (unitseam_qs_is_of (v.e, upper.c_str ()) == 0);
    }
}

/* ================================================================ R: xcache_remove_by_sha1 */

namespace
{
  struct world
  {
    entry base { Q };
    entry v1 { Q + vkey (SEC, USEC, 1) };
    entry v2 { Q + vkey (SEC, USEC, 2) };
    entry v_old { Q + vkey (SEC - 3600, 5, 1) };	/* a variant of an older generation */
    entry other { "select * from u where a=?:0 " };
    entry other_v { "select * from u where a=?:0 " + vkey (SEC, USEC, 1) };
    entry lit { "select * from t where s=' /* bind variant 1.000001 #1 */'" };
  };
}

TEST_CASE ("R1 removal by the sha1 of a variant: the base entry and the variants of every generation of the query go, "
	   "nothing else", "[contract]")
{
  world w;
  reset_map ({&w.other, &w.v1, &w.base, &w.lit, &w.v2, &w.other_v, &w.v_old});
  xcache_remove_by_sha1 (NULL, w.v2.own_sha1 ().c_str ());
  REQUIRE (g_inv_calls == 1);
  CHECK (g_inv_check != unitseam_qs_related_fn ());	/* not the own-sha1 check */
  CHECK (g_inv_arg == w.base.own_sha1 ());	/* the query found by the variant */
  CHECK (removed (w.base));
  CHECK (removed (w.v1));
  CHECK (removed (w.v2));
  CHECK (removed (w.v_old));
  CHECK_FALSE (removed (w.other));
  CHECK_FALSE (removed (w.other_v));
  CHECK_FALSE (removed (w.lit));
  CHECK (g_removed.size () == 4);
  /* the find step walks the whole map (the lock-free iterator ends its transaction when it returns NULL) */
  int made, calls, nulls;
  unitseam_qs_iter_counts (&made, &calls, &nulls);
  CHECK (made == 1);
  CHECK (calls == (int) g_map.size () + 1);
  CHECK (nulls == 1);
}

TEST_CASE ("R2 removal by the sha1 of the base entry: the base and all its variants", "[contract]")
{
  world w;
  reset_map ({&w.v1, &w.other, &w.base, &w.v_old, &w.other_v, &w.v2});
  xcache_remove_by_sha1 (NULL, w.base.own_sha1 ().c_str ());
  REQUIRE (g_inv_calls == 1);
  CHECK (g_inv_arg == w.base.own_sha1 ());
  CHECK (removed (w.base));
  CHECK (removed (w.v1));
  CHECK (removed (w.v2));
  CHECK (removed (w.v_old));
  CHECK_FALSE (removed (w.other));
  CHECK_FALSE (removed (w.other_v));
  CHECK (g_removed.size () == 4);
}

TEST_CASE ("R3 the base entry left the cache before its variants: removal by its sha1 still takes the variants",
	   "[contract]")
{
  world w;
  reset_map ({&w.v1, &w.other, &w.v_old, &w.other_v});
  xcache_remove_by_sha1 (NULL, w.base.own_sha1 ().c_str ());
  REQUIRE (g_inv_calls == 1);
  CHECK (g_inv_arg == w.base.own_sha1 ());	/* not found: the argument itself */
  CHECK (removed (w.v1));
  CHECK (removed (w.v_old));
  CHECK_FALSE (removed (w.other));
  CHECK_FALSE (removed (w.other_v));
  CHECK (g_removed.size () == 2);
}

TEST_CASE ("R4 [control] a plain query, and a query with a key-like string: only that entry", "[contract]")
{
  world w;
  reset_map ({&w.base, &w.v1, &w.other, &w.lit, &w.other_v});
  xcache_remove_by_sha1 (NULL, w.other.own_sha1 ().c_str ());
  CHECK (removed (w.other));
  CHECK (removed (w.other_v));	/* the variant of 'other' is of that query */
  CHECK (g_removed.size () == 2);

  reset_map ({&w.base, &w.v1, &w.other, &w.lit, &w.other_v});
  xcache_remove_by_sha1 (NULL, w.lit.own_sha1 ().c_str ());
  CHECK (removed (w.lit));
  CHECK (g_removed.size () == 1);
}

TEST_CASE ("R5 [control] a sha1 no entry has and no query has: nothing removed; cache disabled: no walk", "[contract]")
{
  world w;
  reset_map ({&w.base, &w.v1, &w.other});
  xcache_remove_by_sha1 (NULL, "00000000 00000000 00000000 00000000 00000000");
  CHECK (g_inv_calls == 1);
  CHECK (g_removed.empty ());

  reset_map ({&w.base, &w.v1, &w.other});
  unitseam_qs_enable (false);
  xcache_remove_by_sha1 (NULL, w.base.own_sha1 ().c_str ());
  CHECK (g_inv_calls == 0);
  int made, calls, nulls;
  unitseam_qs_iter_counts (&made, &calls, &nulls);
  CHECK (made == 0);
  unitseam_qs_enable (true);
}

TEST_CASE ("PR9224 R-h (current behavior): removal by the sha1 of a variant whose share key has a quote takes that "
	   "variant only; by the base's sha1 leaves that variant", "[defect]")
{
  const std::string share = SHARE_KEY_HEAD " dba.v'1:1]";
  entry base (Q + share);
  entry v1 (Q + vkey (SEC, USEC, 1) + share);
  entry v2 (Q + vkey (SEC, USEC, 2) + share);
  reset_map ({&base, &v1, &v2});
  xcache_remove_by_sha1 (NULL, v1.own_sha1 ().c_str ());
  CHECK (removed (v1));
  CHECK_FALSE (removed (base));
  CHECK_FALSE (removed (v2));

  reset_map ({&base, &v1, &v2});
  xcache_remove_by_sha1 (NULL, base.own_sha1 ().c_str ());
  CHECK (removed (base));
  CHECK_FALSE (removed (v1));
  CHECK_FALSE (removed (v2));
}
