/*
 * PR#9330 (CBRD-28848) work_memory.c -- an area registered backed_by_heap = true must report bytes that rtmem
 * untunable already holds.  workmem_get_non_workarea_untunable_bytes () subtracts what such an area reports
 * (heap_backed_used_bytes) from untunable, and workmem_area_set_used () leaves g_rtmem_tunable alone for it.
 * Hash GROUP BY registers its table this way (query_executor.c qexec_alloc_agg_hash_context ()) and reports
 * context->hash_size (qexec_hash_gby_keep_budget ()), but its groups live in the slab's fixed heap
 * (query_aggregate.cpp qdata_slab_create () -> db_create_fixed_heap () -> heaplayers MallocHeap): malloc,
 * which rtmem untunable never counted.  Those bytes are then taken off the other memory instead.
 *
 *   C1 [contract] AUTO: area A (heap-backed) reports 40 MiB that untunable does hold (other untunable 50 MiB,
 *      untunable 90 MiB in all): B gets the 10 MiB left of a 100 MiB target
 *   D1 [defect] AUTO: A reports the same 40 MiB but untunable holds only the other 50 MiB (A's bytes are malloc):
 *      B gets 40 MiB, the operators and the other memory then hold 130 MiB of a 100 MiB target
 *      (PASS = defect present)
 *   C2 [contract] the same 40 MiB reported off the heap (backed_by_heap = false): B gets the 10 MiB left
 */
#include "catch.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>

typedef struct rtmem_query_account rtmem_query_account_t;
typedef struct workmem_area
{
  bool registered;
  bool counted_in_auto;
  bool backed_by_heap;
  size_t floor_bytes;
  size_t op_max_bytes;
  size_t grant_bytes;
  size_t used_bytes;
  size_t reported_used_bytes;
  rtmem_query_account_t *account;
} workmem_area_t;

extern size_t workmem_area_acquire (workmem_area_t * area, bool backed_by_heap, size_t floor_bytes,
				    size_t op_max_bytes, rtmem_query_account_t * account);
extern bool workmem_area_set_used (workmem_area_t * area, size_t new_used_bytes);
extern void workmem_area_release (workmem_area_t * area);

/* fakes for runtime_memory.c: untunable is what the test says rtmem holds; tunable is what areas off the heap added */
static int64_t fake_untunable = 0;
static int64_t fake_tunable = 0;
bool rtmem_is_under_pressure (void) { return false; }
int64_t rtmem_get_untunable_bytes (void) { return fake_untunable; }
void rtmem_account_ref (rtmem_query_account_t *) { }
void rtmem_account_unref (rtmem_query_account_t *) { }
void rtmem_account_add_tunable (rtmem_query_account_t *, int64_t) { }
void rtmem_account_tunable_delta (int64_t d) { fake_tunable += d; }
void rtmem_check_pressure_hook_account (rtmem_query_account_t *) { }
void rtmem_check_pressure_hook (void) { }

extern void wm_test_set_cfg (size_t target, int policy, bool initialized);
extern void wm_test_reset_counters (void);
extern int64_t wm_test_heap_backed (void);

static const size_t MiB = 1024 * 1024;
enum { AUTO = 0, MANUAL = 1 };

/* A is granted 40 MiB, fills it and reports it; then B asks for up to 40 MiB.  other = untunable not of A */
static size_t
second_grant (bool a_heap_backed, bool a_bytes_in_untunable, workmem_area_t * a, workmem_area_t * b)
{
  const size_t other = 50 * MiB;

  wm_test_reset_counters ();
  wm_test_set_cfg (100 * MiB, AUTO, true);
  fake_untunable = 0;
  fake_tunable = 0;
  size_t ga = workmem_area_acquire (a, a_heap_backed, 256 * 1024, 40 * MiB, NULL);
  REQUIRE (ga == 40 * MiB);
  fake_untunable = (int64_t) (other + (a_bytes_in_untunable ? 40 * MiB : 0));
  (void) workmem_area_set_used (a, 40 * MiB);
  return workmem_area_acquire (b, true, 256 * 1024, 40 * MiB, NULL);
}

TEST_CASE ("C1 [contract] AUTO: a heap-backed area whose bytes are in untunable leaves the next acquire the rest of the target")
{
  workmem_area_t a, b;
  size_t gb = second_grant (true, true, &a, &b);
  CHECK (gb == 10 * MiB);
  workmem_area_release (&b);
  workmem_area_release (&a);
}

TEST_CASE ("D1 [defect] AUTO: a heap-backed area whose bytes are malloc (hash GROUP BY's slab) has them taken off the other memory, the next acquire overshoots the target (PASS = defect present)")
{
  workmem_area_t a, b;
  size_t gb = second_grant (true, false, &a, &b);
  /* what rtmem's hard limit sees: untunable + tunable, without A's 40 MiB */
  CHECK (gb == 40 * MiB);
  CHECK (fake_untunable + fake_tunable == (int64_t) (50 * MiB));
  /* what is held: the other 50 + A 40 + B 40 */
  CHECK ((size_t) fake_untunable + 40 * MiB + gb == 130 * MiB);
  workmem_area_release (&b);
  workmem_area_release (&a);
}

TEST_CASE ("C2 [contract] AUTO: the same malloc bytes reported off the heap (backed_by_heap = false) leave the next acquire the rest of the target")
{
  workmem_area_t a, b;
  size_t gb = second_grant (false, false, &a, &b);
  CHECK (gb == 10 * MiB);
  CHECK (fake_untunable + fake_tunable == (int64_t) (90 * MiB));
  workmem_area_release (&b);
  workmem_area_release (&a);
  CHECK (wm_test_heap_backed () == 0);
}
