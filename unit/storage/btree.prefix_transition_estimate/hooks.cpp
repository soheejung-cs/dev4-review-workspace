/*
 * unitseam appendix for src/storage/btree.c (compiled at the end of that TU) - for
 * unit/storage/btree.prefix_transition_estimate (CBRD-28783, PR#9082).
 *
 * Gives the test a BTREE_STATS_ENV (static struct of btree.c) and calls the static functions of the sampled prefix
 * estimate:
 *   btree_get_stats_midxkey ()             - counts a pair and its prefix transitions unless the key starts a leaf
 *   btree_get_stats_leaf_boundary_pair ()  - pairs the saved last key with the record the scan stands on
 *   btree_get_stats_transition_estimate () - 1 + (keys - 1) * transitions[level] / pairs
 * The key elements are INTEGERs; the test fakes pr_midxkey_get_element_nocopy, tp_value_compare, pr_clear_value,
 * spage_get_record, btree_node_number_of_keys and (seam) btree_read_record.
 */
static BTREE_STATS unitseam_stats;
static INT64 unitseam_pkeys[BTREE_STATS_PKEYS_NUM];
static BTREE_STATS_ENV unitseam_env;
static TP_DOMAIN unitseam_midxkey_domain;
static TP_DOMAIN unitseam_int_domain;
alignas (16) static char unitseam_midxkey_type_mem[sizeof (PR_TYPE)];
alignas (16) static char unitseam_int_type_mem[sizeof (PR_TYPE)];

struct unitseam_env_view
{
  bool leaf_first_key;
  long long leaf_pairs;
  long long transitions[BTREE_STATS_PKEYS_NUM];
  long long pkeys[BTREE_STATS_PKEYS_NUM];
};

/* a fresh environment as btree_get_stats () sets it up for the AR sampling */
void
unitseam_env_reset (int pkeys_num, long long keys, bool midxkey_type)
{
  int i;

  memset (&unitseam_env, 0, sizeof (unitseam_env));
  memset (&unitseam_stats, 0, sizeof (unitseam_stats));
  memset (unitseam_pkeys, 0, sizeof (unitseam_pkeys));
  reinterpret_cast < PR_TYPE * >(unitseam_midxkey_type_mem)->id = DB_TYPE_MIDXKEY;
  reinterpret_cast < PR_TYPE * >(unitseam_int_type_mem)->id = DB_TYPE_INTEGER;
  unitseam_midxkey_domain.type = reinterpret_cast < PR_TYPE * >(unitseam_midxkey_type_mem);
  unitseam_int_domain.type = reinterpret_cast < PR_TYPE * >(unitseam_int_type_mem);

  unitseam_stats.keys = keys;
  unitseam_stats.pkeys_size = pkeys_num;
  unitseam_stats.pkeys = unitseam_pkeys;
  unitseam_env.stat_info = &unitseam_stats;
  unitseam_env.pkeys_val_num = pkeys_num;
  for (i = 0; i < pkeys_num; i++)
    {
      unitseam_env.pkeys_val[i].domain.general_info.type = DB_TYPE_NULL;
      unitseam_env.pkeys_val[i].domain.general_info.is_null = 1;
      unitseam_env.pkeys_val[i].need_clear = false;
    }
  unitseam_env.leaf_first_key = true;
  unitseam_env.leaf_pairs = 0;
  for (i = 0; i < BTREE_STATS_PKEYS_NUM; i++)
    {
      unitseam_env.leaf_transitions[i] = 0;
    }
  unitseam_env.btree_scan.btid_int.key_type = midxkey_type ? &unitseam_midxkey_domain : &unitseam_int_domain;
}

/* the AR loop sets this when it starts a sampled leaf */
void
unitseam_start_leaf (void)
{
  unitseam_env.leaf_first_key = true;
}

/* the scan position after the loop over the sampled leaf */
void
unitseam_set_scan (PAGE_PTR c_page, short volid, int pageid, int slot_id)
{
  unitseam_env.btree_scan.C_page = c_page;
  unitseam_env.btree_scan.C_vpid.volid = volid;
  unitseam_env.btree_scan.C_vpid.pageid = pageid;
  unitseam_env.btree_scan.slot_id = slot_id;
}

void
unitseam_set_counts (long long keys, long long pairs, const long long *transitions, int n)
{
  int i;

  unitseam_stats.keys = keys;
  unitseam_env.leaf_pairs = pairs;
  for (i = 0; i < n; i++)
    {
      unitseam_env.leaf_transitions[i] = transitions[i];
    }
}

int
unitseam_midxkey (DB_MIDXKEY * midxkey)
{
  return btree_get_stats_midxkey (NULL, &unitseam_env, midxkey);
}

int
unitseam_boundary (short volid, int pageid)
{
  VPID leaf_vpid;

  leaf_vpid.volid = volid;
  leaf_vpid.pageid = pageid;
  return btree_get_stats_leaf_boundary_pair (NULL, &unitseam_env, &leaf_vpid);
}

long long
unitseam_estimate (int level)
{
  return (long long) btree_get_stats_transition_estimate (&unitseam_env, level);
}

void
unitseam_env_get (unitseam_env_view * view)
{
  int i;

  view->leaf_first_key = unitseam_env.leaf_first_key;
  view->leaf_pairs = unitseam_env.leaf_pairs;
  for (i = 0; i < BTREE_STATS_PKEYS_NUM; i++)
    {
      view->transitions[i] = unitseam_env.leaf_transitions[i];
      view->pkeys[i] = unitseam_pkeys[i];
    }
}

void
unitseam_env_set_pages (int pages)
{
  unitseam_stats.pages = pages;
}

int
unitseam_ar_sampling (void)
{
  return btree_get_stats_with_AR_sampling (NULL, &unitseam_env);
}
