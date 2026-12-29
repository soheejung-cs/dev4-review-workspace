/*
 * Contract suite -- CBRD-28783 (PR#9082): the sampled prefix distinct estimate from the prefix transitions of
 * adjacent key pairs (src/storage/btree.c, SERVER_MODE).
 *   btree_get_stats_midxkey             -- a key that starts a sampled leaf (leaf_first_key) is not paired with the key
 *                                          before (another sampled leaf); any other key adds one pair and one
 *                                          transition per level from the first differing column down.
 *   btree_get_stats_leaf_boundary_pair  -- pairs the last key of the sampled leaf (pkeys_val) with the first non-fence
 *                                          record from the scan position of the next leaf; nothing when no key of the
 *                                          leaf was paired, the index is not MIDXKEY, there is no next leaf (C_page
 *                                          NULL) or the scan is still on the sampled leaf; reads past fence records.
 *   btree_get_stats_transition_estimate -- 1 + (keys - 1) * transitions[level] / pairs, at most keys.
 * Fakes: spage_get_record / btree_node_number_of_keys over fake leaves whose records carry the FENCE flag at
 * OR_OID_SLOTID (the real btree_leaf_is_flaged reads it); btree_read_record (seam) gives a MIDXKEY over INTEGER
 * elements; pr_midxkey_get_element_nocopy, tp_value_compare (NULL < any; ints by value), pr_clear_value.
 * Head only: base (develop) has none of the three as they are here (Duj1 reservoir instead).
 */
#include "catch.hpp"
#include "config.h"
#include "btree.h"
#include "btree_load.h"
#include "slotted_page.h"
#include "object_representation.h"
#include "object_primitive.h"
#include "object_domain.h"
#include "dbtype.h"
#include <cstring>
#include <vector>
#include <map>

struct unitseam_env_view
{
  bool leaf_first_key;
  long long leaf_pairs;
  long long transitions[8];
  long long pkeys[8];
};
void unitseam_env_reset (int pkeys_num, long long keys, bool midxkey_type);
void unitseam_start_leaf (void);
void unitseam_set_scan (PAGE_PTR c_page, short volid, int pageid, int slot_id);
void unitseam_set_counts (long long keys, long long pairs, const long long *transitions, int n);
int unitseam_midxkey (DB_MIDXKEY * midxkey);
int unitseam_boundary (short volid, int pageid);
long long unitseam_estimate (int level);
void unitseam_env_get (unitseam_env_view * view);

/* ---- fake keys and leaves ---- */
struct fake_key
{
  int v[4];
};
struct fake_slot
{
  bool fence;
  fake_key key;
  char *rec;			/* into the page memory of its leaf */
};
struct fake_leaf
{
  char page[2048];		/* PAGE_PTR; records at 128 + 16 * slot */
  std::vector < fake_slot > slots;	/* slot 1 = slots[0] */
  BTREE_NODE_HEADER header;	/* slot 0 (HEADER) */
  int pageid;
};
static std::map < PAGE_PTR, fake_leaf * >g_leaves;
static int g_reads;		/* btree_read_record calls */
static DB_MIDXKEY g_mk;		/* for unitseam_midxkey */

static void
leaf_add (fake_leaf & l, bool fence, int a, int b, int c)
{
  fake_slot s;
  memset (&s, 0, sizeof (s));
  s.fence = fence;
  s.key.v[0] = a;
  s.key.v[1] = b;
  s.key.v[2] = c;
  l.slots.push_back (s);
}

static void
leaf_register (fake_leaf & l)
{
  int slot = 1;
  for (auto & s:l.slots)
    {
      s.rec = l.page + 128 + 16 * slot++;
      memset (s.rec, 0, 16);
      OR_PUT_SHORT (s.rec + OR_OID_SLOTID, s.fence ? 0x1000 : 0);
    }
  g_leaves[l.page] = &l;
}

static DB_MIDXKEY *
mk_of (const fake_key * k, int ncols)
{
  memset (&g_mk, 0, sizeof (g_mk));
  g_mk.buf = (char *) k;
  g_mk.ncolumns = ncols;
  return &g_mk;
}

/* ---- fakes of the functions btree.c calls ---- */
int
btree_node_number_of_keys (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr)
{
  return (int) g_leaves.at (page_ptr)->slots.size ();
}

SCAN_CODE
spage_get_record (THREAD_ENTRY * thread_p, PAGE_PTR pgptr, PGSLOTID slotid, RECDES * recdes, int ispeeking)
{
  fake_leaf *l = g_leaves.at (pgptr);
  if (slotid == HEADER)
    {
      recdes->data = (char *) &l->header;
      recdes->length = recdes->area_size = sizeof (l->header);
      return S_SUCCESS;
    }
  if (slotid < 1 || slotid > (int) l->slots.size ())
    {
      return S_DOESNT_EXIST;
    }
  recdes->data = l->slots[slotid - 1].rec;
  recdes->length = recdes->area_size = 16;
  return S_SUCCESS;
}

int
btree_read_record (THREAD_ENTRY * thread_p, BTID_INT * btid, PAGE_PTR pgptr, RECDES * rec, DB_VALUE * key,
		   void *rec_header, BTREE_NODE_TYPE node_type, bool * clear_key, int *offset, int copy_key,
		   BTREE_SCAN * bts)
{
  fake_leaf *l = g_leaves.at (pgptr);
  g_reads++;
  for (auto & s:l->slots)
    {
      if (s.rec == rec->data)
	{
	  key->domain.general_info.type = DB_TYPE_MIDXKEY;
	  key->domain.general_info.is_null = 0;
	  key->need_clear = false;
	  key->data.midxkey.buf = (char *) &s.key;
	  key->data.midxkey.ncolumns = 3;
	  *clear_key = false;
	  return NO_ERROR;
	}
    }
  return ER_FAILED;
}

int
pr_midxkey_get_element_nocopy (const DB_MIDXKEY * midxkey, int index, DB_VALUE * value, int *prev_indexp,
			       char **prev_ptrp)
{
  const fake_key *k = (const fake_key *) midxkey->buf;
  value->domain.general_info.type = DB_TYPE_INTEGER;
  value->domain.general_info.is_null = 0;
  value->need_clear = false;
  value->data.i = k->v[index];
  return NO_ERROR;
}

DB_VALUE_COMPARE_RESULT
tp_value_compare (const DB_VALUE * value1, const DB_VALUE * value2, int allow_coercion, int total_order)
{
  bool n1 = value1->domain.general_info.is_null, n2 = value2->domain.general_info.is_null;
  if (n1 || n2)
    {
      return (n1 && n2) ? DB_EQ : (n1 ? DB_LT : DB_GT);
    }
  return value1->data.i == value2->data.i ? DB_EQ : (value1->data.i < value2->data.i ? DB_LT : DB_GT);
}

int
pr_clone_value (const DB_VALUE * src, DB_VALUE * dest)
{
  *dest = *src;
  return NO_ERROR;
}

int
pr_clear_value (DB_VALUE * value)
{
  value->need_clear = false;
  return NO_ERROR;
}

static unitseam_env_view
view (void)
{
  unitseam_env_view v;
  unitseam_env_get (&v);
  return v;
}

/* feed a sampled leaf's keys through btree_get_stats_midxkey as the AR loop does */
static void
feed_leaf (const std::vector < fake_key > &keys)
{
  unitseam_start_leaf ();
  for (auto & k:keys)
    {
      REQUIRE (unitseam_midxkey (mk_of (&k, 3)) == NO_ERROR);
    }
}

TEST_CASE ("PR9082 M1: the first key of a sampled leaf is not paired with the last key of the leaf sampled before; "
	   "the other keys add one pair each and a transition from the first differing column down", "[contract]")
{
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{1, 1, 1}}, {{1, 1, 2}}, {{1, 2, 1}}, {{2, 1, 1}} });
  unitseam_env_view v = view ();
  CHECK (v.leaf_pairs == 3);
  CHECK (v.transitions[0] == 1);	/* (1,2,1)->(2,1,1) */
  CHECK (v.transitions[1] == 2);	/* + (1,1,2)->(1,2,1) */
  CHECK (v.transitions[2] == 3);	/* every pair: the whole key is unique */
  CHECK (v.pkeys[0] == 2);		/* pkeys[] still counts the first key (as develop) */

  /* the next sampled leaf starts at an unrelated key: no pair across the jump */
  feed_leaf ({ {{9, 9, 9}}, {{9, 9, 10}} });
  v = view ();
  CHECK (v.leaf_pairs == 4);
  CHECK (v.transitions[0] == 1);
  CHECK (v.transitions[2] == 4);
}

TEST_CASE ("PR9082 B1: the last key of the sampled leaf is paired with the first key of the next leaf the scan "
	   "stands on - a change at column 2 adds transitions at levels 1 and 2 only", "[contract]")
{
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{5, 1, 1}}, {{5, 1, 2}} });	/* pkeys_val = (5,1,2) */
  static fake_leaf next;
  next.slots.clear ();
  leaf_add (next, false, 5, 2, 0);
  leaf_add (next, false, 6, 0, 0);
  leaf_register (next);
  unitseam_set_scan (next.page, 0, 101, 1);
  g_reads = 0;
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  unitseam_env_view v = view ();
  CHECK (v.leaf_pairs == 2);
  CHECK (v.transitions[0] == 0);
  CHECK (v.transitions[1] == 1);
  CHECK (v.transitions[2] == 2);
  CHECK (g_reads == 1);		/* one record of the next leaf */
}

TEST_CASE ("PR9082 B2: a lower fence record at the scan position is passed over; the first non-fence key is paired",
	   "[contract]")
{
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{5, 1, 1}}, {{5, 1, 2}} });
  static fake_leaf next;
  next.slots.clear ();
  leaf_add (next, true, 5, 1, 2);	/* lower fence = copy of the separator */
  leaf_add (next, false, 7, 0, 0);
  leaf_register (next);
  unitseam_set_scan (next.page, 0, 101, 1);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  unitseam_env_view v = view ();
  CHECK (v.leaf_pairs == 2);
  CHECK (v.transitions[0] == 1);
  CHECK (v.transitions[2] == 2);
}

TEST_CASE ("PR9082 B3: no pair when no key of the sampled leaf was paired, the index is not MIDXKEY, there is no next "
	   "leaf, the scan is still on the sampled leaf, or only fence records are left", "[contract]")
{
  static fake_leaf next;
  next.slots.clear ();
  leaf_add (next, false, 9, 0, 0);
  leaf_register (next);

  /* leaf_first_key still true (every record of the sampled leaf was a fence) */
  unitseam_env_reset (3, 0, true);
  unitseam_start_leaf ();
  unitseam_set_scan (next.page, 0, 101, 1);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  CHECK (view ().leaf_pairs == 0);

  /* not a MIDXKEY index */
  unitseam_env_reset (3, 0, false);
  feed_leaf ({ {{1, 1, 1}} });
  unitseam_set_scan (next.page, 0, 101, 1);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  CHECK (view ().leaf_pairs == 0);

  /* rightmost leaf: the scan ended (C_page NULL) */
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{1, 1, 1}} });
  unitseam_set_scan (NULL, -1, -1, 0);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  CHECK (view ().leaf_pairs == 0);

  /* still on the sampled leaf */
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{1, 1, 1}} });
  unitseam_set_scan (next.page, 0, 100, 1);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  CHECK (view ().leaf_pairs == 0);

  /* only an upper fence left from the scan position */
  static fake_leaf fences;
  fences.slots.clear ();
  leaf_add (fences, false, 9, 0, 0);
  leaf_add (fences, true, 9, 9, 9);
  leaf_register (fences);
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{1, 1, 1}} });
  unitseam_set_scan (fences.page, 0, 101, 2);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  CHECK (view ().leaf_pairs == 0);
}

TEST_CASE ("PR9082 B4: (fence keys in the sampled leaf) when the AR loop has already read into the next leaf, the "
	   "scan stands past its first key and the boundary call pairs two keys of the next leaf - still an adjacent "
	   "pair of the index", "[contract]")
{
  /* the AR loop runs key_cnt iterations, fence records included, while btree_find_next_index_record skips fences:
   * with F fence records the loop reads F keys of the next leaf. Here F = 1: the loop's last midxkey call was the
   * first key of the next leaf (6,0,0) (a normal pair with (5,9,9)), and the scan stands on its slot 2. */
  unitseam_env_reset (3, 0, true);
  feed_leaf ({ {{5, 9, 8}}, {{5, 9, 9}}, {{6, 0, 0}} });
  static fake_leaf next;
  next.slots.clear ();
  leaf_add (next, false, 6, 0, 0);
  leaf_add (next, false, 6, 0, 1);
  leaf_register (next);
  unitseam_set_scan (next.page, 0, 101, 2);
  REQUIRE (unitseam_boundary (0, 100) == NO_ERROR);
  unitseam_env_view v = view ();
  CHECK (v.leaf_pairs == 3);	/* (5,9,8)-(5,9,9), (5,9,9)-(6,0,0), (6,0,0)-(6,0,1) */
  CHECK (v.transitions[0] == 1);
  CHECK (v.transitions[1] == 1);
  CHECK (v.transitions[2] == 3);
}

TEST_CASE ("PR9082 E1: transition estimate = 1 + (keys - 1) * transitions / pairs, bounded by keys", "[contract]")
{
  long long t[3] = { 0, 50, 100 };
  unitseam_env_reset (3, 0, true);
  unitseam_set_counts (1000001, 100, t, 3);
  CHECK (unitseam_estimate (0) == 1);	/* no transition: one prefix */
  CHECK (unitseam_estimate (1) == 500001);
  CHECK (unitseam_estimate (2) == 1000001);	/* every pair a transition: the key count */

  /* boundary: keys 0 (an empty expansion) is taken as 1 and the estimate stays 1 */
  unitseam_set_counts (0, 10, t, 3);
  CHECK (unitseam_estimate (2) == 1);

  /* boundary: 2^40 keys keep their INT64 range */
  long long t2[1] = { 1 };
  unitseam_set_counts (1LL << 40, 4, t2, 1);
  CHECK (unitseam_estimate (0) == 1 + ((1LL << 40) - 1) / 4);
}

/* ---- the AR loop with the real btree_find_next_index_record and btree_get_stats_key ---- */
void unitseam_env_set_pages (int pages);
int unitseam_ar_sampling (void);
static fake_leaf *g_ar_leaf;	/* what the fake AR descent returns */
static int g_fixes, g_unfixes;

PAGE_PTR
btree_find_AR_sampling_leaf (THREAD_ENTRY * thread_p, BTID * btid, VPID * pg_vpid, BTREE_STATS * stat_info_p)
{
  pg_vpid->volid = 0;
  pg_vpid->pageid = g_ar_leaf->pageid;
  g_fixes++;
  return g_ar_leaf->page;
}

PAGE_PTR
pgbuf_fix_release (THREAD_ENTRY * thread_p, const VPID * vpid, PAGE_FETCH_MODE fetch_mode,
		   PGBUF_LATCH_MODE request_mode, PGBUF_LATCH_CONDITION condition)
{
  for (auto & e:g_leaves)
    {
      if (e.second->pageid == vpid->pageid)
	{
	  g_fixes++;
	  return e.first;
	}
    }
  return NULL;
}

void
pgbuf_unfix (THREAD_ENTRY * thread_p, PAGE_PTR pgptr)
{
  g_unfixes++;
}

bool
pgbuf_check_page_ptype (THREAD_ENTRY * thread_p, PAGE_PTR pgptr, PAGE_TYPE ptype)
{
  return true;
}

SPAGE_SLOT *
spage_get_slot (PAGE_PTR page_p, PGSLOTID slot_id)
{
  static SPAGE_SLOT slot;
  memset (&slot, 0, sizeof (slot));
  slot.offset_to_record = 128 + 16 * slot_id;
  slot.record_length = 16;
  slot.record_type = REC_HOME;
  return &slot;
}

char *
or_unpack_oid (char *ptr, OID * oid)
{
  oid->pageid = 0;
  oid->volid = 0;
  oid->slotid = OR_GET_SHORT (ptr + OR_OID_SLOTID);
  return ptr + OR_OID_SIZE;
}

BTREE_NODE_HEADER *
btree_get_node_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr)
{
  return &g_leaves.at (page_ptr)->header;
}

static void
leaf_link (fake_leaf & l, int pageid, int prev, int next)
{
  memset (&l.header, 0, sizeof (l.header));
  l.pageid = pageid;
  l.header.node_level = 1;
  l.header.prev_vpid.volid = prev < 0 ? NULL_VOLID : 0;
  l.header.prev_vpid.pageid = prev;
  l.header.next_vpid.volid = next < 0 ? NULL_VOLID : 0;
  l.header.next_vpid.pageid = next;
}

TEST_CASE ("PR9082 L1: (real AR loop) a sampled leaf with a lower and an upper fence - the key_cnt iterations read the "
	   "first key of the next leaf too, and the boundary call pairs the next leaf's first and second keys", "[contract]")
{
  static fake_leaf a, b;
  a.slots.clear ();
  b.slots.clear ();
  leaf_add (a, true, 1, 0, 0);	/* lower fence */
  leaf_add (a, false, 1, 0, 1);
  leaf_add (a, false, 1, 0, 2);
  leaf_add (a, false, 1, 0, 3);
  leaf_add (a, true, 2, 0, 0);	/* upper fence */
  leaf_add (b, true, 2, 0, 0);	/* lower fence */
  leaf_add (b, false, 2, 0, 0);
  leaf_add (b, false, 3, 0, 0);
  leaf_add (b, false, 3, 0, 1);
  leaf_add (b, true, 4, 0, 0);
  leaf_link (a, 100, -1, 101);
  leaf_link (b, 101, 100, -1);
  leaf_register (a);
  leaf_register (b);
  g_ar_leaf = &a;
  g_fixes = g_unfixes = 0;

  unitseam_env_reset (3, 0, true);
  unitseam_env_set_pages (5000);
  REQUIRE (unitseam_ar_sampling () == NO_ERROR);
  unitseam_env_view v = view ();
  /* per draw: (1,0,1)-(1,0,2), (1,0,2)-(1,0,3), (1,0,3)-(2,0,0) [the real boundary, read by the loop],
   * and the boundary call's (2,0,0)-(3,0,0) inside leaf b */
  CHECK (v.leaf_pairs == 4 * 5000);
  CHECK (v.transitions[0] == 2 * 5000);
  CHECK (v.transitions[2] == 4 * 5000);
  CHECK (g_fixes == g_unfixes);
}

TEST_CASE ("PR9082 L2: (real AR loop) a sampled leaf without fences - the boundary call pairs the last key with the "
	   "first key of the next leaf", "[contract]")
{
  static fake_leaf a, b;
  a.slots.clear ();
  b.slots.clear ();
  leaf_add (a, false, 1, 0, 1);
  leaf_add (a, false, 1, 0, 2);
  leaf_add (b, false, 2, 0, 0);
  leaf_add (b, false, 3, 0, 0);
  leaf_link (a, 100, -1, 101);
  leaf_link (b, 101, 100, -1);
  leaf_register (a);
  leaf_register (b);
  g_ar_leaf = &a;
  g_fixes = g_unfixes = 0;

  unitseam_env_reset (3, 0, true);
  unitseam_env_set_pages (5000);
  REQUIRE (unitseam_ar_sampling () == NO_ERROR);
  unitseam_env_view v = view ();
  CHECK (v.leaf_pairs == 2 * 5000);	/* (1,0,1)-(1,0,2), (1,0,2)-(2,0,0) */
  CHECK (v.transitions[0] == 1 * 5000);
  CHECK (g_fixes == g_unfixes);
}
