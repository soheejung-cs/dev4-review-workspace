/* unitseam appendix to src/query/query_executor.c (same TU) -- PR#9213 (CBRD-28346) 0d35e6a72: the page batch
 * GROUP BY index's share of max_agg_hash_size (aggregate_hash_value::batch_bytes).
 *
 * A hand-built table: an MHT_TABLE whose LRU list only is used (lru_head/lru_tail, as qexec_gby_index_add (),
 * qexec_gby_index_note (), qexec_gby_index_evicted (), qexec_gby_index_uncharge_all () and
 * qexec_hash_gby_keep_budget () read it), N groups (HENTRY + AGGREGATE_HASH_VALUE, batch_slot -1).  A "row-path
 * insert" appends a group at the LRU tail and adds its table size (UH_GROUP_BYTES, as qexec_hash_gby_agg_tuple ()
 * adds qdata_get_agg_hkey_size () + qdata_get_agg_hvalue_size ()), then calls the REAL qexec_hash_gby_keep_budget ()
 * the way the row path does after a tuple, and around it the consume's note / evicted replay
 * (qexec_batch_gby_consume_chunk () lines 18573-18599), then the REAL qexec_gby_index_add ().
 *
 * Fakes of other TUs (defined here, the TU only declares them): qdata_get_agg_hkey_size () / hvalue_size () return
 * UH_GROUP_BYTES split 100/100 (fixed width, the size the insert added); qdata_save_agg_hentry_to_list () and
 * qfile_add_tuple_to_list () succeed and count; mht_rem () unlinks the key's entry from the LRU (it never calls the
 * free callback: the fixture owns the objects) and marks it gone; db_private_*_release () are malloc/free. */

#define UH_GROUP_BYTES 200
#define UH_MAX 8192

static MHT_TABLE uh_ht;
static HENTRY uh_he[UH_MAX];
static AGGREGATE_HASH_VALUE uh_val[UH_MAX];
static AGGREGATE_HASH_KEY uh_key[UH_MAX];
static bool uh_live[UH_MAX];
static AGGREGATE_HASH_CONTEXT uh_ctx;
static XASL_NODE uh_xasl;
static QEXEC_BATCH_GBY *uh_st;
static int uh_n;
int unitseam_uh_saves = 0;

int
qdata_get_agg_hkey_size (cubquery::aggregate_hash_key * key)
{
  return UH_GROUP_BYTES / 2;
}

int
qdata_get_agg_hvalue_size (cubquery::aggregate_hash_value * value, bool ret_delta)
{
  int old = ret_delta ? value->curr_size : 0;
  value->curr_size = UH_GROUP_BYTES / 2;
  return UH_GROUP_BYTES / 2 - old;
}

int
qdata_save_agg_hentry_to_list (cubthread::entry * thread_p, cubquery::aggregate_hash_key * key,
			       cubquery::aggregate_hash_value * value, DB_VALUE * temp_dbval_array,
			       qfile_list_id * list_id, const unsigned int *key_hash)
{
  unitseam_uh_saves++;
  return NO_ERROR;
}

int
qfile_add_tuple_to_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, QFILE_TUPLE tpl)
{
  return NO_ERROR;
}

static void
uh_unlink (HENTRY_PTR he)
{
  if (he->lru_prev != NULL)
    he->lru_prev->lru_next = he->lru_next;
  else
    uh_ht.lru_head = he->lru_next;
  if (he->lru_next != NULL)
    he->lru_next->lru_prev = he->lru_prev;
  else
    uh_ht.lru_tail = he->lru_prev;
  he->lru_next = he->lru_prev = NULL;
}

static void
uh_append (HENTRY_PTR he)
{
  he->lru_prev = uh_ht.lru_tail;
  he->lru_next = NULL;
  if (uh_ht.lru_tail != NULL)
    uh_ht.lru_tail->lru_next = he;
  else
    uh_ht.lru_head = he;
  uh_ht.lru_tail = he;
}

int
mht_rem (MHT_TABLE * ht, const void *key, int (*rem_func) (const void *key, void *data, void *args), void *func_args)
{
  int i = (int) ((const AGGREGATE_HASH_KEY *) key - uh_key);

  uh_unlink (&uh_he[i]);
  uh_live[i] = false;
  uh_ht.nentries--;
  return NO_ERROR;
}

extern "C" void *
db_private_alloc_release (THREAD_ENTRY * thrd, size_t size, bool rc_track)
{
  return malloc (size);
}

extern "C" void
db_private_free_release (THREAD_ENTRY * thrd, void *ptr, bool rc_track)
{
  free (ptr);
}

extern "C" void *
db_private_realloc_release (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track)
{
  return realloc (ptr, size);
}

/* ---- the scenario API (test.cpp) ---- */

int
unitseam_uh_entry_size (void)
{
  return (int) sizeof (QEXEC_GBY_ENTRY);
}

void
unitseam_uh_reset (void)
{
  if (uh_st != NULL)
    {
      qexec_batch_gby_destroy (NULL, uh_st);
      uh_st = NULL;
    }
  memset (&uh_ht, 0, sizeof (uh_ht));
  memset (uh_he, 0, sizeof (uh_he));
  memset (uh_val, 0, sizeof (uh_val));
  memset (uh_key, 0, sizeof (uh_key));
  memset (uh_live, 0, sizeof (uh_live));
  memset (&uh_ctx, 0, sizeof (uh_ctx));
  memset (&uh_xasl, 0, sizeof (uh_xasl));
  uh_ctx.hash_table = &uh_ht;
  uh_ctx.state = HS_ACCEPT_ALL;
  uh_ctx.tuple_count = 1000000;	/* the abandon's ratio stays low: keep_budget evicts, never dumps */
  uh_xasl.proc.buildlist.agg_hash_context = &uh_ctx;
  /* as qexec_batch_gby_create () leaves it (zeroed, on_trace false: thread_is_on_trace () needs a thread) */
  uh_st = (QEXEC_BATCH_GBY *) malloc (sizeof (QEXEC_BATCH_GBY));
  memset (uh_st, 0, sizeof (*uh_st));
  uh_st->xasl = &uh_xasl;
  uh_n = 0;
  unitseam_uh_saves = 0;
}

static void
uh_keybytes (int g, int len, int spelling, unsigned char *buf)
{
  int i;

  for (i = 0; i < len; i++)
    buf[i] = (unsigned char) (i * 7 + 1);
  memcpy (buf, &g, sizeof (int));
  buf[len - 1] ^= (unsigned char) spelling;
}

/* a row of a NEW group g (key bytes of len, spelling variant) through the row path and the index, as the consume
 * does; returns qexec_gby_index_add ()'s answer (false: the index cannot grow, the node would go off) */
int
unitseam_uh_new_group (int g, int len, int spelling)
{
  unsigned char kb[QEXEC_GBY_KEY_MAX];
  HENTRY_PTR note_he[QEXEC_GBY_EVICT_NOTE];
  int note_slot[QEXEC_GBY_EVICT_NOTE];
  int n_note, before, evicted;

  uh_keybytes (g, len, spelling, kb);
  n_note = qexec_gby_index_note (uh_st, &uh_ctx, note_he, note_slot);
  before = (int) uh_ht.nentries;
  /* the row path's insert ... */
  uh_he[g].key = &uh_key[g];
  uh_he[g].data = &uh_val[g];
  uh_val[g].batch_slot = -1;
  uh_val[g].batch_bytes = 0;
  uh_live[g] = true;
  uh_append (&uh_he[g]);
  uh_ht.nentries++;
  uh_ctx.group_count++;
  uh_ctx.tuple_count++;
  uh_ctx.hash_size += qdata_get_agg_hkey_size (&uh_key[g]) + qdata_get_agg_hvalue_size (&uh_val[g], false);
  /* ... and its budget check */
  if (uh_ctx.hash_size > (int) qexec_hash_gby_mem_limit ())
    {
      (void) qexec_hash_gby_keep_budget (NULL, &uh_ctx, NULL, false);
    }
  evicted = before + 1 - (int) uh_ht.nentries;
  if (evicted != 0)
    {
      qexec_gby_index_evicted (NULL, uh_st, &uh_ctx, note_he, note_slot, n_note, evicted);
      uh_st->seen_evictions = uh_ctx.evictions;
    }
  if (!uh_live[g])
    {
      return 1;			/* evicted by its own insert: nothing to index */
    }
  return qexec_gby_index_add (NULL, uh_st, &uh_ctx, kb, len, qexec_gby_hash_bytes (kb, len)) ? 1 : 0;
}

/* a row of group g (live) under another spelling, which the row path finds: the group moves to the LRU tail */
int
unitseam_uh_respell (int g, int len, int spelling)
{
  unsigned char kb[QEXEC_GBY_KEY_MAX];

  uh_keybytes (g, len, spelling, kb);
  uh_unlink (&uh_he[g]);
  uh_append (&uh_he[g]);
  uh_ctx.tuple_count++;
  return qexec_gby_index_add (NULL, uh_st, &uh_ctx, kb, len, qexec_gby_hash_bytes (kb, len)) ? 1 : 0;
}

/* one budget call that frees at least k groups (a group that grew a lot, as a MIN/MAX of a string): the budget is
 * lowered for that call only, then the consume's replay; returns the groups freed */
extern unsigned long unitseam_uh_limit;

int
unitseam_uh_evict_burst (int k)
{
  HENTRY_PTR note_he[QEXEC_GBY_EVICT_NOTE];
  int note_slot[QEXEC_GBY_EVICT_NOTE];
  int n_note = qexec_gby_index_note (uh_st, &uh_ctx, note_he, note_slot), before = (int) uh_ht.nentries;
  unsigned long saved = unitseam_uh_limit;

  unitseam_uh_limit = (unsigned long) (uh_ctx.hash_size - k * (UH_GROUP_BYTES + 100) - 1);	/* >= k groups */
  (void) qexec_hash_gby_keep_budget (NULL, &uh_ctx, NULL, false);
  unitseam_uh_limit = saved;
  if (before != (int) uh_ht.nentries)
    {
      qexec_gby_index_evicted (NULL, uh_st, &uh_ctx, note_he, note_slot, n_note, before - (int) uh_ht.nentries);
      uh_st->seen_evictions = uh_ctx.evictions;
    }
  return before - (int) uh_ht.nentries;
}

int unitseam_uh_hash_size (void) { return uh_ctx.hash_size; }
int unitseam_uh_live_count (void) { return (int) uh_ht.nentries; }
int unitseam_uh_n_entries (void) { return uh_st->n_entries; }
int unitseam_uh_slots (void) { return uh_st->index == NULL ? 0 : (int) uh_st->mask + 1; }
unsigned unitseam_uh_max_slots (void) { return qexec_gby_index_max_slots (); }
int unitseam_uh_batch_bytes (int g) { return uh_val[g].batch_bytes; }
int unitseam_uh_live (int g) { return uh_live[g] ? 1 : 0; }

/* what hash_size should be: the live groups' table bytes plus their charges */
int
unitseam_uh_expected (void)
{
  HENTRY_PTR he;
  int s = 0;

  for (he = uh_ht.lru_head; he != NULL; he = he->lru_next)
    s += UH_GROUP_BYTES + ((AGGREGATE_HASH_VALUE *) he->data)->batch_bytes;
  return s;
}

/* the sum of the charges of live groups, and how many live groups the index finds under (g, len, spelling) */
int
unitseam_uh_found (int g, int len, int spelling)
{
  unsigned char kb[QEXEC_GBY_KEY_MAX];
  QEXEC_GBY_ENTRY *e;

  uh_keybytes (g, len, spelling, kb);
  e = qexec_gby_index_find (uh_st, kb, len, qexec_gby_hash_bytes (kb, len));
  return (e != NULL && e->hentry == &uh_he[g]) ? 1 : (e != NULL ? -1 : 0);
}

void
unitseam_uh_clear (void)
{
  qexec_gby_index_clear (NULL, uh_st);
}

void
unitseam_uh_destroy (void)
{
  qexec_batch_gby_destroy (NULL, uh_st);
  uh_st = NULL;
}
