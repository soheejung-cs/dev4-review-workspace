/* ---- external_sort.run_shape hooks: sort_run_find () and sort_nk_few_runs () are this file's own (static) ----
 *
 * The records are SORT_RECs the hooks own: the key in s.original.pageid, the arrival index (the record's id) in
 * s.original.volid.  The comparator is an int comparison of the keys (sort_param->cmp_fn's contract: <0, 0, >0 on the
 * slots' records); it counts its calls and, while es_hook_base is set, the lowest and highest slot index it read.
 *
 * sort_nk_few_runs () is new in PR#9209: reached through a template (the device of optimizer/histogram_cl.char_keys)
 * so that a revision without it compiles and reports -1 ("absent") instead.
 */
#include <climits>
#include <type_traits>
#include <vector>

namespace unitseam_absent
{
  struct absent_t
  {
  };
  template <typename... A> absent_t sort_nk_few_runs (A &&...);
}
using namespace unitseam_absent;

static char **es_hook_base = NULL;
static long es_hook_lo, es_hook_hi, es_hook_ncmp;

static void
es_hook_note (const void *p)
{
  long idx;

  if (es_hook_base == NULL)
    {
      return;
    }
  idx = (long) ((char **) p - es_hook_base);
  if (idx < es_hook_lo)
    {
      es_hook_lo = idx;
    }
  if (idx > es_hook_hi)
    {
      es_hook_hi = idx;
    }
}

static int
es_hook_cmp (const void *a, const void *b, void *arg)
{
  const SORT_REC *ra = *(SORT_REC * const *) a;
  const SORT_REC *rb = *(SORT_REC * const *) b;

  (void) arg;
  es_hook_ncmp++;
  es_hook_note (a);
  es_hook_note (b);
  return (ra->s.original.pageid < rb->s.original.pageid) ? -1 : (ra->s.original.pageid > rb->s.original.pageid);
}

static std::vector<SORT_REC> es_hook_recs;
static std::vector<char *> es_hook_slots;

static void
es_hook_load (const int *keys, long n)
{
  long i;

  es_hook_recs.assign ((size_t) n, SORT_REC ());
  es_hook_slots.assign ((size_t) n, (char *) NULL);
  for (i = 0; i < n; i++)
    {
      es_hook_recs[i].next = NULL;
      es_hook_recs[i].s.original.pageid = keys[i];
      es_hook_recs[i].s.original.volid = (INT16) (i & 0x7fff);
      es_hook_recs[i].s.original.offset = 0;
      es_hook_slots[i] = (char *) &es_hook_recs[i];
    }
}

template <typename C>
static int
es_hook_few_runs_t (C * ctx, long first, long n)
{
  using R = decltype (::sort_nk_few_runs (ctx, first, n));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      return -1;
    }
  else
    {
      return ::sort_nk_few_runs (ctx, first, n) ? 1 : 0;
    }
}

/*
 * es_hook_few_runs () - sort_nk_few_runs () on n records with these keys
 *   return: 1 true, 0 false, -1 the function is absent at this revision
 *   first(in): the first slot out of order; -1: found as sort_nk_run_sort () finds it (the first slot after which the
 *              neighbours have gone both up and down; n when they never have -- the caller then does not ask)
 *   first_used, lo, hi, ncmp(out): the first passed, the lowest and highest slot read and the comparisons made by
 *                                  sort_nk_few_runs () alone
 */
int
es_hook_few_runs (const int *keys, long n, long first, long *first_used, long *lo, long *hi, long *ncmp)
{
  SORT_NK_CTX ctx;
  int r;

  es_hook_load (keys, n);
  memset (&ctx, 0, sizeof (ctx));
  ctx.base = es_hook_slots.data ();
  ctx.cmp_fn = es_hook_cmp;
  ctx.cmp_arg = NULL;

  if (first < 0)
    {
      bool asc = true, desc = true;
      int c;

      for (first = 1; first < n; first++)
	{
	  c = es_hook_cmp (&ctx.base[first - 1], &ctx.base[first], NULL);
	  if (c > 0)
	    {
	      asc = false;
	    }
	  else if (c < 0)
	    {
	      desc = false;
	    }
	  if (!asc && !desc)
	    {
	      break;
	    }
	}
    }
  *first_used = first;

  es_hook_base = ctx.base;
  es_hook_lo = LONG_MAX;
  es_hook_hi = LONG_MIN;
  es_hook_ncmp = 0;
  r = es_hook_few_runs_t (&ctx, first, n);
  es_hook_base = NULL;
  *lo = es_hook_lo;
  *hi = es_hook_hi;
  *ncmp = es_hook_ncmp;
  return r;
}

/* ---- sort_run_find () ---- */

static std::vector<SRUN> es_hook_runs;

/*
 * es_hook_run_find () - sort_run_find () once on n records with these keys, from slot top
 *   elim(in): true SORT_ELIM_DUP, false SORT_DUP
 *   start, stop(out): the SRUN pushed; new_top(out): *top after the call
 */
void
es_hook_run_find (const int *keys, long n, long top, bool elim, long *start, long *stop, long *new_top)
{
  SORT_STACK st;
  SRUN srun[4];

  es_hook_load (keys, n);
  st.top = -1;
  st.srun = srun;
  sort_run_find (es_hook_slots.data (), &top, &st, n, es_hook_cmp, NULL, elim ? SORT_ELIM_DUP : SORT_DUP);
  *start = srun[st.top].start;
  *stop = srun[st.top].stop;
  *new_top = top;
}

/*
 * es_hook_find_all () - sort_run_find () from slot 0 until the records are used up, as sort_run_sort () calls it (no
 *                       merge between): the runs, in order
 *   return: number of runs; es_hook_run () gives each
 */
long
es_hook_find_all (const int *keys, long n, bool elim)
{
  SORT_STACK st;
  long top = 0;

  es_hook_load (keys, n);
  es_hook_runs.assign ((size_t) n + 1, SRUN ());
  st.top = -1;
  st.srun = es_hook_runs.data ();
  while (top < n)
    {
      sort_run_find (es_hook_slots.data (), &top, &st, n, es_hook_cmp, NULL, elim ? SORT_ELIM_DUP : SORT_DUP);
    }
  return st.top + 1;
}

void
es_hook_run (long i, long *start, long *stop)
{
  *start = es_hook_runs[i].start;
  *stop = es_hook_runs[i].stop;
}

/* the slot i after the calls: INT_MIN when it is NULL (a duplicate taken out), else the record's key */
int
es_hook_slot_key (long i)
{
  return es_hook_slots[i] == NULL ? INT_MIN : ((SORT_REC *) es_hook_slots[i])->s.original.pageid;
}

/* the ids of the records chained from slot i (SORT_DUP: the record and those sort_append () put behind it) */
std::vector<int>
es_hook_slot_chain (long i)
{
  std::vector<int> ids;
  SORT_REC *r;

  for (r = (SORT_REC *) es_hook_slots[i]; r != NULL; r = r->next)
    {
      ids.push_back (r->s.original.volid);
    }
  return ids;
}
