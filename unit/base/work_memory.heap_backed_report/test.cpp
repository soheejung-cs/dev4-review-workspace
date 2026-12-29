/*
 * PR#9330 (CBRD-28848) work_memory.c -- heap-backed areas must report their usage, or the bytes are counted twice.
 * An operator that allocates from query_ctx (backed_by_heap = true) has those bytes in rtmem untunable already;
 * workmem_get_non_workarea_untunable_bytes () subtracts only what the area reported (heap_backed_used_bytes).
 * Until the area reports, its bytes sit both in untunable and inside its own grant (granted_bytes), so the next
 * acquire sees them twice.  query_hash_join.c's serial vectorized build fast path (hjoin_batch_build_consume)
 * appends to the retain arena without reporting, so this is the state it leaves while it fills.
 *
 *   C1 [contract] AUTO: area A (heap-backed) is granted 40 MiB and has used 40 MiB that it reported; area B
 *      then gets its full 40 MiB out of a 100 MiB target
 *   C2 [contract] AUTO: the same 40 MiB used but not reported: B gets only 20 MiB -- A's bytes are counted once
 *      in untunable and once in A's grant
 *   C3 [contract] release returns active_workareas, granted_bytes and heap_backed_used_bytes to 0 in both cases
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
extern void workmem_area_add_used_concurrent (workmem_area_t * area, int64_t delta_bytes);
extern void workmem_area_release (workmem_area_t * area);

/* fakes for runtime_memory.c: untunable is what the test says the query_ctx holds; no pressure, no aborts */
static int64_t fake_untunable = 0;
bool rtmem_is_under_pressure (void) { return false; }
int64_t rtmem_get_untunable_bytes (void) { return fake_untunable; }
void rtmem_account_ref (rtmem_query_account_t *) { }
void rtmem_account_unref (rtmem_query_account_t *) { }
void rtmem_account_add_tunable (rtmem_query_account_t *, int64_t) { }
void rtmem_account_tunable_delta (int64_t) { }
void rtmem_check_pressure_hook_account (rtmem_query_account_t *) { }
void rtmem_check_pressure_hook (void) { }

extern void wm_test_set_cfg (size_t target, int policy, bool initialized);
extern void wm_test_reset_counters (void);
extern int64_t wm_test_active (void);
extern int64_t wm_test_granted (void);
extern int64_t wm_test_heap_backed (void);

static const size_t MiB = 1024 * 1024;
enum { AUTO = 0, MANUAL = 1 };

static size_t
second_grant (bool a_reports, workmem_area_t * a, workmem_area_t * b)
{
  wm_test_reset_counters ();
  wm_test_set_cfg (100 * MiB, AUTO, true);
  fake_untunable = 0;
  size_t ga = workmem_area_acquire (a, true, 256 * 1024, 40 * MiB, NULL);
  REQUIRE (ga == 40 * MiB);
  fake_untunable = 40 * MiB;	/* A filled its retain arena from query_ctx */
  if (a_reports)
    {
      workmem_area_add_used_concurrent (a, (int64_t) (40 * MiB));
    }
  return workmem_area_acquire (b, true, 256 * 1024, 40 * MiB, NULL);
}

TEST_CASE ("C1 [contract] AUTO: a heap-backed area that reports its usage leaves the rest of the target to the next acquire")
{
  workmem_area_t a, b;
  size_t gb = second_grant (true, &a, &b);
  CHECK (gb == 40 * MiB);
  CHECK (wm_test_heap_backed () == (int64_t) (40 * MiB));
  workmem_area_release (&b);
  workmem_area_release (&a);
}

TEST_CASE ("C2 [contract] AUTO: unreported heap-backed usage is counted in untunable and in the grant, the next acquire loses it")
{
  workmem_area_t a, b;
  size_t gb = second_grant (false, &a, &b);
  CHECK (gb == 20 * MiB);
  CHECK (wm_test_heap_backed () == 0);
  workmem_area_release (&b);
  workmem_area_release (&a);
}

TEST_CASE ("C3 [contract] release returns the counters to 0 whether or not the area reported")
{
  for (int r = 0; r < 2; r++)
    {
      workmem_area_t a, b;
      (void) second_grant (r == 0, &a, &b);
      workmem_area_release (&b);
      workmem_area_release (&a);
      CHECK (wm_test_active () == 0);
      CHECK (wm_test_granted () == 0);
      CHECK (wm_test_heap_backed () == 0);
    }
}
