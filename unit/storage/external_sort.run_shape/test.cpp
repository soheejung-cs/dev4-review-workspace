/*
 * PR#9209 (CBRD-28866) -- the shape of the runs the in-memory sort finds (src/storage/external_sort.c, server):
 *
 *   sort_nk_few_runs () (new, static): from a sample of about 1024 neighbours after `first` (one pair per step of
 *   (n - first) / 1024, at a pseudo-random place in the step), tell whether the slots are a few long runs in order --
 *   false once the direction of the sampled non-equal pairs turns more than 16 times.  sort_nk_run_sort () then
 *   declines the normalized key sort and lets sort_run_sort () merge the runs with the comparator.
 *
 *   sort_run_find () (changed, static): the keys equal to the first one now belong to the run in either direction --
 *   the first pair of different keys decides it.  Before, a first pair of equal keys made the run ascending, so
 *   5,5,5,4,4,3 was the run 5,5,5 and then the run 4,4,3.
 *
 *   W1-W9   [contract] sort_nk_few_runs () -- absent at base (-1): every case FAILs there (new code, no comparison)
 *   R1-R2   [contract] head shape: equal keys then descending is one run (base cuts after the equal keys: FAIL there)
 *   R3-R7   [contract] both: all equal keys, length 2 and 1, equal keys then ascending, chain order of the equal group
 *   R8      [contract] both: random sweep -- runs partition the slots, each run strictly ascending after it, the
 *                      duplicates taken out (SORT_ELIM_DUP) or chained (SORT_DUP: every record once, chain ids falling)
 *   R9      [contract] head shape: random sweep -- every run is as long as the longer of the non-decreasing and the
 *                      non-increasing prefix of what is left (base FAIL: a run that starts with equal keys is
 *                      non-decreasing only)
 *
 * Real code: external_sort.c (the TU; hooks.cpp reaches the static functions).  Faked: the comparator only -- an int
 * comparison of the keys the hooks store in SORT_REC.s.original.pageid (cmp_fn's contract: <0 / 0 / >0), counting
 * its calls and the slots it reads.  No server resource is touched by either function.
 */
#include "catch.hpp"

#include <algorithm>
#include <climits>
#include <random>
#include <set>
#include <vector>

int es_hook_few_runs (const int *keys, long n, long first, long *first_used, long *lo, long *hi, long *ncmp);
void es_hook_run_find (const int *keys, long n, long top, bool elim, long *start, long *stop, long *new_top);
long es_hook_find_all (const int *keys, long n, bool elim);
void es_hook_run (long i, long *start, long *stop);
int es_hook_slot_key (long i);
std::vector<int> es_hook_slot_chain (long i);

/* ---- sort_nk_few_runs () ---- */

struct few_result
{
  int r;			/* 1 true, 0 false, -1 absent */
  long first, lo, hi, ncmp;
};

static few_result
few (const std::vector<int> &k, long first = -1)
{
  few_result f;

  f.r = es_hook_few_runs (k.data (), (long) k.size (), first, &f.first, &f.lo, &f.hi, &f.ncmp);
  return f;
}

/* reps runs of 1..len, ascending (asc) or descending, by turns when mixed */
static std::vector<int>
runs (int reps, int len, bool asc, bool mixed = false)
{
  std::vector<int> k;
  int r, i;
  bool up;

  for (r = 0; r < reps; r++)
    {
      up = mixed ? (r % 2 == 0) : asc;
      for (i = 1; i <= len; i++)
	{
	  k.push_back (up ? i : len + 1 - i);
	}
    }
  return k;
}

static std::vector<int>
shuffled (long n, unsigned seed)
{
  std::vector<int> k ((size_t) n);
  long i;

  for (i = 0; i < n; i++)
    {
      k[i] = (int) i;
    }
  std::mt19937 g (seed);
  std::shuffle (k.begin (), k.end (), g);
  return k;
}

/* small and large by turns: 1, 1000000, 2, 999999, ... -- every neighbour turns */
static std::vector<int>
alternating (long n)
{
  std::vector<int> k ((size_t) n);
  long i;

  for (i = 0; i < n; i++)
    {
      k[i] = (i % 2 == 0) ? (int) (1 + i / 2) : (int) (1000000 - i / 2);
    }
  return k;
}

/* first slots of 0, then m = n - first slots whose neighbours go `seg` pairs one way, `seg` the other, ...: exactly
 * `turns` turns, the last way kept to the end */
static std::vector<int>
zigzag (long first, long m, int seg, int turns)
{
  std::vector<int> k ((size_t) (first + m), 0);
  long p;
  int s;

  REQUIRE ((long) (turns + 1) * seg <= m - 1);
  k[first] = 0;
  for (p = 0; p + 1 < m; p++)
    {
      s = (int) std::min<long> (p / seg, turns);
      k[first + p + 1] = k[first + p] + ((s % 2 == 0) ? 1 : -1);
    }
  return k;
}

static void
check_reads (const few_result & f, long n)
{
  /* the sampled pairs are within [first, n - 1] */
  CHECK (f.lo >= f.first);
  CHECK (f.hi <= n - 1);
}

TEST_CASE ("W1: ascending long runs (1..2000 four times) are few runs", "[contract][few_runs]")
{
  std::vector<int> k = runs (4, 2000, true);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.first == 2000);
  CHECK (f.r == 1);
  check_reads (f, (long) k.size ());
}

TEST_CASE ("W2: a random order is not few runs (8000 slots, and 2^20 slots)", "[contract][few_runs]")
{
  std::vector<int> k = shuffled (8000, 7);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.r == 0);
  check_reads (f, (long) k.size ());

  std::vector<int> big = shuffled (1L << 20, 11);
  f = few (big);
  CHECK (f.r == 0);
  check_reads (f, (long) big.size ());
}

TEST_CASE ("W3: keys all equal are few runs (no pair turns; the caller does not ask, its first reaches n)",
	   "[contract][few_runs]")
{
  std::vector<int> k (4096, 42);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.first == (long) k.size ());	/* sort_nk_run_sort () goes to in_order before sort_nk_few_runs () */

  f = few (k, 1);
  CHECK (f.r == 1);
  check_reads (f, (long) k.size ());
}

TEST_CASE ("W4: descending long runs (2000..1 four times) are few runs", "[contract][few_runs]")
{
  std::vector<int> k = runs (4, 2000, false);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.first == 2000);
  CHECK (f.r == 1);
}

TEST_CASE ("W5: long runs ascending and descending by turns are few runs; equal keys in a run (either way) do not count",
	   "[contract][few_runs]")
{
  std::vector<int> k = runs (4, 2000, true, true);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.r == 1);

  /* 1,1,1,2,2,2,..,2000,2000,2000 four times */
  std::vector<int> d;
  for (int r = 0; r < 4; r++)
    {
      for (int i = 1; i <= 2000; i++)
	{
	  d.insert (d.end (), 3, i);
	}
    }
  f = few (d);
  CHECK (f.r == 1);

  /* 2000,2000,2000,1999,...,1,1,1 four times: in a descending run an equal pair is neither way either (counted as
   * the comparator's "not greater" it would turn the run at every plateau) */
  std::vector<int> e;
  for (int r = 0; r < 4; r++)
    {
      for (int i = 2000; i >= 1; i--)
	{
	  e.insert (e.end (), 3, i);
	}
    }
  f = few (e);
  CHECK (f.r == 1);
}

TEST_CASE ("W6: small and large keys by turns are not few runs (odd step 7, and step 1)", "[contract][few_runs]")
{
  std::vector<int> k = alternating (8000);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.first == 2);
  CHECK (f.r == 0);

  std::vector<int> s = alternating (1500);	/* n - first < 1024: step 1, every pair */
  f = few (s);
  CHECK (f.r == 0);
}

TEST_CASE ("W7: step 1 (n - first < 1024 and == 1024): 16 turns are few runs, 17 are not", "[contract][few_runs]")
{
  long first = 1000;

  SECTION ("n - first = 500")
  {
    std::vector<int> a = zigzag (first, 500, 20, 16);
    std::vector<int> b = zigzag (first, 500, 20, 17);
    few_result fa = few (a, first), fb = few (b, first);

    REQUIRE (fa.r != -1);
    CHECK (fa.r == 1);
    CHECK (fb.r == 0);
    CHECK (fa.ncmp == 500 - 1);	/* every pair once */
    check_reads (fa, (long) a.size ());
  }
  SECTION ("n - first = 1024")
  {
    std::vector<int> a = zigzag (first, 1024, 40, 16);
    std::vector<int> b = zigzag (first, 1024, 40, 17);
    few_result fa = few (a, first), fb = few (b, first);

    REQUIRE (fa.r != -1);
    CHECK (fa.r == 1);
    CHECK (fb.r == 0);
    CHECK (fa.ncmp == 1024 - 1);
    check_reads (fa, (long) a.size ());
  }
  SECTION ("n - first = 1 (no pair)")
  {
    std::vector<int> a (1100, 0);
    few_result fa = few (a, 1099);

    REQUIRE (fa.r != -1);
    CHECK (fa.r == 1);
    CHECK (fa.ncmp == 0);
  }
}

TEST_CASE ("W8: n - first very large (2^20 slots): about 1024 comparisons, within [first, n - 1]",
	   "[contract][few_runs]")
{
  std::vector<int> k = runs (16, 65536, true);	/* first = 65536, step 960 */
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.first == 65536);
  CHECK (f.r == 1);
  CHECK (f.ncmp <= 1025);
  check_reads (f, (long) k.size ());

  /* the last step's place is cut at n - 1: a step that does not divide n - first */
  std::vector<int> odd = runs (3, 100003, false);
  f = few (odd);
  CHECK (f.r == 1);
  CHECK (f.ncmp <= 2048);
  check_reads (f, (long) odd.size ());
}

TEST_CASE ("W9: small and large keys by turns with an even step (8) are not few runs -- the place in each step varies",
	   "[contract][few_runs]")
{
  /* first = 2, n - first = 8192: step 8; a pair a fixed distance into each step would always see the same side */
  std::vector<int> k = alternating (8194);
  few_result f = few (k);

  REQUIRE (f.r != -1);
  CHECK (f.first == 2);
  CHECK (f.r == 0);
}

/* ---- sort_run_find () ---- */

struct one_run
{
  long start, stop, top;
  std::vector<int> slots;	/* INT_MIN: NULL */
};

static one_run
find_one (const std::vector<int> &k, bool elim, long top = 0)
{
  one_run o;
  long i;

  es_hook_run_find (k.data (), (long) k.size (), top, elim, &o.start, &o.stop, &o.top);
  for (i = 0; i < (long) k.size (); i++)
    {
      o.slots.push_back (es_hook_slot_key (i));
    }
  return o;
}

static const int N = INT_MIN;

TEST_CASE ("R1: 5,5,5,4,4,3 is one run (SORT_ELIM_DUP): 3 duplicates out, 3,4,5 left -- base cuts after 5,5,5",
	   "[contract][run_find]")
{
  std::vector<int> k = { 5, 5, 5, 4, 4, 3 };
  one_run o = find_one (k, true);

  CHECK (o.top == 6);
  CHECK (o.start == 3);
  CHECK (o.stop == 5);
  CHECK (o.slots == std::vector<int> ({ N, N, N, 3, 4, 5 }));

  /* the run ends at the first pair against its direction: 5,5,4 then 9 */
  std::vector<int> e = { 5, 5, 4, 9, 9 };
  o = find_one (e, true);
  CHECK (o.top == 3);
  CHECK (o.start == 1);
  CHECK (o.stop == 2);
  CHECK (o.slots[1] == 4);
  CHECK (o.slots[2] == 5);
}

TEST_CASE ("R2: 5,5,5,4,4,3 is one run (SORT_DUP): survivors 3,4,5 carrying 1, 2, 3 records -- base cuts after 5,5,5",
	   "[contract][run_find]")
{
  std::vector<int> k = { 5, 5, 5, 4, 4, 3 };
  one_run o = find_one (k, false);

  CHECK (o.top == 6);
  CHECK (o.start == 3);
  CHECK (o.stop == 5);
  CHECK (o.slots == std::vector<int> ({ N, N, N, 3, 4, 5 }));
  CHECK (es_hook_slot_chain (3) == std::vector<int> ({ 5 }));
  CHECK (es_hook_slot_chain (4) == std::vector<int> ({ 4, 3 }));
  CHECK (es_hook_slot_chain (5) == std::vector<int> ({ 2, 1, 0 }));
}

TEST_CASE ("R3: keys all equal are one run of one survivor (both options)", "[contract][run_find]")
{
  std::vector<int> k (5, 7);
  one_run o = find_one (k, true);

  CHECK (o.top == 5);
  CHECK (o.start == 4);
  CHECK (o.stop == 4);
  CHECK (o.slots == std::vector<int> ({ N, N, N, N, 7 }));

  o = find_one (k, false);
  CHECK (o.top == 5);
  CHECK (o.start == 4);
  CHECK (o.stop == 4);
  CHECK (es_hook_slot_chain (4) == std::vector<int> ({ 4, 3, 2, 1, 0 }));
}

TEST_CASE ("R4: length 2 (equal, descending, ascending) and length 1", "[contract][run_find]")
{
  one_run o = find_one ({ 5, 5 }, true);
  CHECK (o.top == 2);
  CHECK (o.start == 1);
  CHECK (o.stop == 1);
  CHECK (o.slots == std::vector<int> ({ N, 5 }));

  o = find_one ({ 5, 5 }, false);
  CHECK (o.start == 1);
  CHECK (es_hook_slot_chain (1) == std::vector<int> ({ 1, 0 }));

  o = find_one ({ 5, 4 }, true);
  CHECK (o.top == 2);
  CHECK (o.start == 0);
  CHECK (o.stop == 1);
  CHECK (o.slots == std::vector<int> ({ 4, 5 }));

  o = find_one ({ 4, 5 }, false);
  CHECK (o.top == 2);
  CHECK (o.slots == std::vector<int> ({ 4, 5 }));

  /* the last two slots, equal; then the last slot alone */
  o = find_one ({ 1, 9, 9 }, true, 1);
  CHECK (o.top == 3);
  CHECK (o.start == 2);
  CHECK (o.stop == 2);
  o = find_one ({ 1, 2, 3 }, true, 2);
  CHECK (o.top == 3);
  CHECK (o.start == 2);
  CHECK (o.stop == 2);
}

TEST_CASE ("R5: equal keys then ascending is one run (as before)", "[contract][run_find]")
{
  one_run o = find_one ({ 5, 5, 5, 6, 7, 3 }, true);

  CHECK (o.top == 5);
  CHECK (o.start == 2);
  CHECK (o.stop == 4);
  CHECK (o.slots == std::vector<int> ({ N, N, 5, 6, 7, 3 }));
}

TEST_CASE ("R6: a descending run with equal keys inside, not at its head, is one run (as before)", "[contract][run_find]")
{
  one_run o = find_one ({ 6, 5, 5, 4, 9 }, true);

  CHECK (o.top == 4);
  CHECK (o.start == 1);
  CHECK (o.stop == 3);
  CHECK (o.slots == std::vector<int> ({ N, 4, 5, 6, 9 }));
}

TEST_CASE ("R7: SORT_DUP chains the equal keys at the head of a run as before: the later record carries the earlier ones",
	   "[contract][run_find]")
{
  /* the group 5,5,5 (ids 0,1,2): ascending after it, and descending after it (head: one run; base: the run 5,5,5) */
  one_run o = find_one ({ 5, 5, 5, 6 }, false);
  CHECK (o.slots[2] == 5);
  CHECK (es_hook_slot_chain (2) == std::vector<int> ({ 2, 1, 0 }));

  o = find_one ({ 5, 5, 5, 4 }, false);
  long s;
  for (s = 0; s < 4; s++)
    {
      if (o.slots[s] == 5)
	{
	  break;
	}
    }
  REQUIRE (s < 4);
  CHECK (es_hook_slot_chain (s) == std::vector<int> ({ 2, 1, 0 }));
}

/* keys in [0, dom), n of them; with dom small, equal neighbours are common */
static std::vector<int>
small_domain (long n, int dom, unsigned seed)
{
  std::vector<int> k ((size_t) n);
  std::mt19937 g (seed);
  long i;

  for (i = 0; i < n; i++)
    {
      k[i] = (int) (g () % (unsigned) dom);
    }
  /* runs of the same key now and then */
  for (i = 0; i + 8 < n; i += 97)
    {
      std::fill (k.begin () + i, k.begin () + i + 1 + (long) (g () % 7), k[i]);
    }
  return k;
}

static long
prefix_len (const std::vector<int> &k, long from, int dir)
{
  long j = from + 1;

  while (j < (long) k.size () && (dir > 0 ? k[j - 1] <= k[j] : k[j - 1] >= k[j]))
    {
      j++;
    }
  return j - from;
}

TEST_CASE ("R8: random sweep (both options): the runs partition the slots, each strictly ascending, every record kept once",
	   "[contract][run_find]")
{
  int dom, opt;
  unsigned seed;

  for (seed = 1; seed <= 40; seed++)
    {
      for (dom = 2; dom <= 64; dom *= 4)
	{
	  for (opt = 0; opt < 2; opt++)
	    {
	      std::vector<int> k = small_domain (500, dom, seed * 131 + (unsigned) dom);
	      bool elim = (opt == 0);
	      long nruns = es_hook_find_all (k.data (), (long) k.size (), elim);
	      long r, begin = 0, start, stop, i;
	      bool ok = true;

	      for (r = 0; r < nruns && ok; r++)
		{
		  es_hook_run (r, &start, &stop);
		  std::set<int> distinct (k.begin () + begin, k.begin () + stop + 1);
		  std::multiset<int> ids;

		  ok = ok && (begin <= start && start <= stop);
		  for (i = begin; i < start && ok; i++)
		    {
		      ok = (es_hook_slot_key (i) == N);
		    }
		  for (i = start; i <= stop && ok; i++)
		    {
		      ok = (es_hook_slot_key (i) != N) && (i == start || es_hook_slot_key (i - 1) < es_hook_slot_key (i));
		      if (ok && !elim)
			{
			  std::vector<int> c = es_hook_slot_chain (i);
			  for (size_t j = 0; j < c.size () && ok; j++)
			    {
			      ok = (k[c[j]] == es_hook_slot_key (i)) && (j == 0 || c[j - 1] > c[j]);
			      ids.insert (c[j]);
			    }
			}
		    }
		  ok = ok && ((long) distinct.size () == stop - start + 1);
		  if (ok && !elim)
		    {
		      ok = ((long) ids.size () == stop - begin + 1);
		      for (i = begin; i <= stop && ok; i++)
			{
			  ok = (ids.count ((int) i) == 1);
			}
		    }
		  if (!ok)
		    {
		      INFO ("seed " << seed << " dom " << dom << " elim " << elim << " run " << r << " [" << begin << ", "
			    << stop << "] start " << start);
		      CHECK (ok);
		    }
		  begin = stop + 1;
		}
	      CHECK (begin == (long) k.size ());
	    }
	}
    }
}

TEST_CASE ("R9: random sweep: every run is as long as the longer non-decreasing / non-increasing prefix -- base: a run "
	   "starting with equal keys is non-decreasing only", "[contract][run_find]")
{
  int dom, opt;
  unsigned seed;
  long shorter = 0, checked = 0;

  for (seed = 1; seed <= 40; seed++)
    {
      for (dom = 2; dom <= 64; dom *= 4)
	{
	  for (opt = 0; opt < 2; opt++)
	    {
	      std::vector<int> k = small_domain (500, dom, seed * 131 + (unsigned) dom);
	      long nruns = es_hook_find_all (k.data (), (long) k.size (), opt == 0);
	      long r, begin = 0, start, stop, want;

	      for (r = 0; r < nruns; r++)
		{
		  es_hook_run (r, &start, &stop);
		  want = std::max (prefix_len (k, begin, 1), prefix_len (k, begin, -1));
		  checked++;
		  if (stop - begin + 1 != want)
		    {
		      shorter++;
		    }
		  begin = stop + 1;
		}
	    }
	}
    }
  INFO ("runs " << checked << ", not the longer prefix " << shorter);
  CHECK (checked > 0);
  CHECK (shorter == 0);
}
