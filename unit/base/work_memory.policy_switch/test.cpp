/*
 * PR#9330 (CBRD-28848) work_memory.c -- grant/release pairing across policy switches and the pre-reservation bound.
 * The four runtime_memory.c calls reached here are faked below (no untunable bytes, no pressure, no account refs).
 *
 *   C1 [contract] AUTO: two acquires on a 100 MiB target with an 80 MiB op max sum to at most the target;
 *      releasing both puts active_workareas and granted_bytes back to 0
 *   C2 [contract] AUTO -> MANUAL: an area acquired under AUTO and released after the switch to MANUAL
 *      still takes itself out of both counters (counted_in_auto)
 *   D1 [defect] MANUAL -> AUTO: an area acquired under MANUAL holds op_max but is in neither counter, so an
 *      AUTO acquire after the switch is granted as if it were alone: the two grants sum past the target
 *      (PASS = defect present)
 *   D2 [defect] floor: once the target is used up each further acquire is still granted floor_bytes, so
 *      concurrent acquires do overshoot the target, against the comment at the CAS loop
 *      (PASS = defect present)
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
extern void workmem_area_release (workmem_area_t * area);
/* fakes for runtime_memory.c (C++ linkage, as work_memory.c is compiled as C++) */
bool rtmem_is_under_pressure (void) { return false; }
int64_t rtmem_get_untunable_bytes (void) { return 0; }
void rtmem_account_ref (rtmem_query_account_t *) { }
void rtmem_account_unref (rtmem_query_account_t *) { }

extern void wm_test_set_cfg (size_t target, int policy, bool initialized);
extern void wm_test_reset_counters (void);
extern int64_t wm_test_active (void);
extern int64_t wm_test_granted (void);

static const size_t MiB = 1024 * 1024;
enum { AUTO = 0, MANUAL = 1 };

TEST_CASE ("C1 [contract] AUTO: two grants sum to at most the target, release returns the counters to 0")
{
  wm_test_reset_counters ();
  wm_test_set_cfg (100 * MiB, AUTO, true);
  workmem_area_t a, b;
  size_t ga = workmem_area_acquire (&a, false, 0, 80 * MiB, NULL);
  size_t gb = workmem_area_acquire (&b, false, 0, 80 * MiB, NULL);
  CHECK (ga + gb <= 100 * MiB);
  CHECK (wm_test_active () == 2);
  CHECK (wm_test_granted () == (int64_t) (ga + gb));
  workmem_area_release (&a);
  workmem_area_release (&b);
  CHECK (wm_test_active () == 0);
  CHECK (wm_test_granted () == 0);
}

TEST_CASE ("C2 [contract] AUTO -> MANUAL: an area counted under AUTO leaves both counters when released under MANUAL")
{
  wm_test_reset_counters ();
  wm_test_set_cfg (100 * MiB, AUTO, true);
  workmem_area_t a;
  (void) workmem_area_acquire (&a, true, 0, 80 * MiB, NULL);
  wm_test_set_cfg (100 * MiB, MANUAL, true);
  workmem_area_release (&a);
  CHECK (wm_test_active () == 0);
  CHECK (wm_test_granted () == 0);
}

TEST_CASE ("D1 [defect] MANUAL -> AUTO: a MANUAL-era area is invisible, the AUTO grant after the switch overshoots the target (PASS = defect present)")
{
  wm_test_reset_counters ();
  wm_test_set_cfg (100 * MiB, MANUAL, true);
  workmem_area_t a, b;
  size_t ga = workmem_area_acquire (&a, true, 0, 80 * MiB, NULL);
  wm_test_set_cfg (100 * MiB, AUTO, true);
  size_t gb = workmem_area_acquire (&b, true, 0, 80 * MiB, NULL);
  CHECK (ga == 80 * MiB);
  CHECK (gb == 80 * MiB);
  CHECK (ga + gb > 100 * MiB);
  CHECK (wm_test_active () == 1);
  workmem_area_release (&b);
  workmem_area_release (&a);
  CHECK (wm_test_active () == 0);
  CHECK (wm_test_granted () == 0);
}

TEST_CASE ("D2 [defect] floor: acquires past the target are still granted floor_bytes, the sum overshoots (PASS = defect present)")
{
  wm_test_reset_counters ();
  wm_test_set_cfg (100 * MiB, AUTO, true);
  workmem_area_t w[4];
  size_t sum = 0;
  for (int i = 0; i < 4; i++)
    {
      sum += workmem_area_acquire (&w[i], false, 30 * MiB, 60 * MiB, NULL);
    }
  CHECK (sum > 100 * MiB);
  CHECK (wm_test_granted () == (int64_t) sum);
  for (int i = 0; i < 4; i++)
    {
      workmem_area_release (&w[i]);
    }
  CHECK (wm_test_granted () == 0);
}
