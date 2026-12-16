/* PR#9213 (CBRD-28346) 0d35e6a72 "[fix] Count the batch GROUP BY index memory in the aggregate hash budget" --
 * src/query/query_executor.c: each indexed group adds aggregate_hash_value::batch_bytes (two index slots + its long
 * key buffer) to the table's hash_size; it is given back when the entry is removed (qexec_gby_index_remove ()), when
 * the index is cleared or freed (qexec_gby_index_uncharge_all () over the table's LRU), and by the table's eviction
 * (qexec_hash_gby_keep_budget ()); the index slots stop at half the budget (qexec_gby_index_max_slots ()).
 * Invariant under test: hash_size == sum over live groups of (table bytes + batch_bytes), after any mix of adds,
 * re-spellings, evictions (one at a time and in bursts past the 8-entry note), clears and the node's destroy. */
#include "catch.hpp"
#include <cstdint>

unsigned long unitseam_uh_limit = 64 * 1024;

/* seam: max_agg_hash_size, read once by the real function (static local) -- here read every call */
uint64_t
qexec_hash_gby_mem_limit (void)
{
  return unitseam_uh_limit;
}

void unitseam_uh_reset (void);
int unitseam_uh_entry_size (void);
int unitseam_uh_new_group (int g, int len, int spelling);
int unitseam_uh_respell (int g, int len, int spelling);
int unitseam_uh_evict_burst (int k);
int unitseam_uh_hash_size (void);
int unitseam_uh_live_count (void);
int unitseam_uh_n_entries (void);
int unitseam_uh_slots (void);
unsigned unitseam_uh_max_slots (void);
int unitseam_uh_batch_bytes (int g);
int unitseam_uh_live (int g);
int unitseam_uh_expected (void);
int unitseam_uh_found (int g, int len, int spelling);
void unitseam_uh_clear (void);
void unitseam_uh_destroy (void);

TEST_CASE ("B1 an indexed group adds two slots, a long key also its key-block buffer class", "[contract]")
{
  unitseam_uh_limit = 64 * 1024;
  unitseam_uh_reset ();
  const int E = unitseam_uh_entry_size ();
  REQUIRE (unitseam_uh_new_group (0, 8, 0) == 1);
  CHECK (unitseam_uh_batch_bytes (0) == 2 * E);
  REQUIRE (unitseam_uh_new_group (1, 17, 0) == 1);
  CHECK (unitseam_uh_batch_bytes (1) == 2 * E + 32);
  REQUIRE (unitseam_uh_new_group (2, 40, 0) == 1);
  CHECK (unitseam_uh_batch_bytes (2) == 2 * E + 64);
  REQUIRE (unitseam_uh_new_group (3, 200, 0) == 1);
  CHECK (unitseam_uh_batch_bytes (3) == 2 * E + 256);
  CHECK (unitseam_uh_hash_size () == unitseam_uh_expected ());
  CHECK (unitseam_uh_hash_size () == 4 * 200 + 8 * E + 32 + 64 + 256);
  unitseam_uh_destroy ();
  CHECK (unitseam_uh_hash_size () == 4 * 200);
}

TEST_CASE ("B2 a group re-indexed under another spelling (ci collation) keeps one charge", "[contract]")
{
  unitseam_uh_limit = 64 * 1024;
  unitseam_uh_reset ();
  REQUIRE (unitseam_uh_new_group (5, 24, 0) == 1);
  const int one = unitseam_uh_hash_size ();
  REQUIRE (unitseam_uh_respell (5, 24, 1) == 1);
  REQUIRE (unitseam_uh_respell (5, 24, 2) == 1);
  CHECK (unitseam_uh_n_entries () == 1);
  CHECK (unitseam_uh_hash_size () == one);
  CHECK (unitseam_uh_found (5, 24, 2) == 1);
  CHECK (unitseam_uh_found (5, 24, 0) == 0);
  unitseam_uh_clear ();
  CHECK (unitseam_uh_hash_size () == 200);
  CHECK (unitseam_uh_batch_bytes (5) == 0);
}

TEST_CASE ("B3 the table at its budget evicts group by group: hash_size stays the live groups' bytes plus charges, evicted groups leave the index", "[contract]")
{
  unitseam_uh_limit = 64 * 1024;
  unitseam_uh_reset ();
  int g, bad = 0, stale = 0;
  for (g = 0; g < 2000; g++)
    {
      int len = (g % 3 == 0) ? 40 : 8;
      REQUIRE (unitseam_uh_new_group (g, len, 0) == 1);
      if (unitseam_uh_hash_size () != unitseam_uh_expected ())
	bad++;
    }
  CHECK (bad == 0);
  CHECK (unitseam_uh_live_count () < 2000);		/* it did evict */
  CHECK (unitseam_uh_n_entries () == unitseam_uh_live_count ());
  for (g = 0; g < 2000; g++)
    {
      int len = (g % 3 == 0) ? 40 : 8;
      int f = unitseam_uh_found (g, len, 0);
      if (unitseam_uh_live (g) ? (f != 1) : (f != 0))
	stale++;
    }
  CHECK (stale == 0);
  /* within the budget after the last row-path call, but the last add's charge may sit over it until the next */
  CHECK (unitseam_uh_hash_size () <= (int) unitseam_uh_limit + 2 * unitseam_uh_entry_size () + 64);
  unitseam_uh_destroy ();
  CHECK (unitseam_uh_hash_size () == 200 * unitseam_uh_live_count ());
}

TEST_CASE ("B4 one call that frees more groups than the 8 noted starts the index over without giving a charge back twice", "[contract]")
{
  unitseam_uh_limit = 64 * 1024;
  unitseam_uh_reset ();
  int g;
  for (g = 0; g < 100; g++)
    REQUIRE (unitseam_uh_new_group (g, 20, 0) == 1);
  REQUIRE (unitseam_uh_hash_size () == unitseam_uh_expected ());
  const int freed = unitseam_uh_evict_burst (20);
  CHECK (freed >= 20);
  CHECK (unitseam_uh_n_entries () == 0);		/* evicted > n_note: qexec_gby_index_clear () */
  CHECK (unitseam_uh_hash_size () == unitseam_uh_expected ());
  CHECK (unitseam_uh_hash_size () == 200 * unitseam_uh_live_count ());
  unitseam_uh_destroy ();
  CHECK (unitseam_uh_hash_size () == 200 * unitseam_uh_live_count ());
  /* and a burst within the note (<= 8) on an index that holds every group: drops only those */
  unitseam_uh_reset ();
  for (g = 100; g < 140; g++)
    REQUIRE (unitseam_uh_new_group (g, 20, 0) == 1);
  REQUIRE (unitseam_uh_n_entries () == unitseam_uh_live_count ());
  const int n_before = unitseam_uh_n_entries ();
  const int freed2 = unitseam_uh_evict_burst (3);
  CHECK (freed2 >= 3);
  CHECK (freed2 <= 8);
  CHECK (unitseam_uh_n_entries () == n_before - freed2);
  CHECK (unitseam_uh_hash_size () == unitseam_uh_expected ());
  int stale = 0;
  for (g = 100; g < 140; g++)
    {
      int f = unitseam_uh_found (g, 20, 0);
      if (unitseam_uh_live (g) ? (f != 1) : (f != 0))
	stale++;
    }
  CHECK (stale == 0);
  unitseam_uh_destroy ();
  CHECK (unitseam_uh_hash_size () == 200 * unitseam_uh_live_count ());
}

TEST_CASE ("B5 the index slots stop at half the budget: max_slots is the largest power of two within it, and the index never passes it", "[contract]")
{
  unitseam_uh_limit = 64 * 1024;
  unitseam_uh_reset ();
  const unsigned E = (unsigned) unitseam_uh_entry_size ();
  const unsigned m = unitseam_uh_max_slots ();
  CHECK ((m & (m - 1)) == 0);
  CHECK ((uint64_t) m * E <= unitseam_uh_limit / 2);
  CHECK ((uint64_t) m * 2 * E > unitseam_uh_limit / 2);
  /* a budget the table never reaches with these groups (10M), so only the slot cap stops the index:
   * 64K budget's cap would be m slots; here raise the budget for the table but keep the cap low is not possible
   * (one parameter) -- so drive the index to the cap on a budget whose table holds more groups than m / 2 */
  unitseam_uh_limit = 1024 * 1024;			/* max_slots = 16384 slots of E: index full at 8192 entries */
  unitseam_uh_reset ();
  const unsigned m2 = unitseam_uh_max_slots ();
  int g, ok = 1, refused_at = -1;
  for (g = 0; g < 8000 && ok; g++)
    {
      ok = unitseam_uh_new_group (g, 4, 0);
      if (!ok)
	refused_at = g;
    }
  INFO ("max_slots " << m2 << " slots " << unitseam_uh_slots () << " entries " << unitseam_uh_n_entries ()
	<< " live " << unitseam_uh_live_count () << " refused_at " << refused_at);
  CHECK ((unsigned) unitseam_uh_slots () <= m2);
  CHECK (unitseam_uh_hash_size () == unitseam_uh_expected ());
  unitseam_uh_destroy ();
}

TEST_CASE ("B6 seen as memory: the index array is at most half the budget, the charged share at most what the array and key buffers hold", "[contract]")
{
  unitseam_uh_limit = 256 * 1024;
  unitseam_uh_reset ();
  const int E = unitseam_uh_entry_size ();
  int g;
  for (g = 0; g < 3000; g++)
    REQUIRE (unitseam_uh_new_group (g, 8, 0) == 1);
  const int charged = unitseam_uh_hash_size () - 200 * unitseam_uh_live_count ();
  INFO ("slots " << unitseam_uh_slots () << " entries " << unitseam_uh_n_entries () << " charged " << charged);
  CHECK ((unsigned long) unitseam_uh_slots () * E <= unitseam_uh_limit / 2);
  CHECK (charged == 2 * E * unitseam_uh_n_entries ());
  CHECK (charged <= unitseam_uh_slots () * E);		/* 2 slots a group <= the array (load <= 1/2) */
  unitseam_uh_destroy ();
}
