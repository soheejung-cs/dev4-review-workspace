/*
 * PR#9330 (CBRD-28848) -- a fixed-size consumer (external_sort.c sort_listfile / sort_copy_sort_param) against the
 * pull-based shrink of work_memory.c.
 *
 * The sort takes its grant once (workmem_area_acquire), sizes internal_memory from it, and allocates it in one
 * workmem_buf_alloc.  workmem_buf_alloc -> workmem_area_add_used -> workmem_area_set_used calls
 * workmem_area_check_grant at the end (work_memory.c:385), and that is the only check_grant the sort area ever sees
 * (external_sort.c has no call of its own).  The test drives work_memory.c exactly that way, but calls
 * workmem_area_add_used directly instead of workmem_buf_alloc (same accounting, no rtmem_workbuf_alloc/er_set).
 *
 *   C1 [contract] fresh bound: the grant equals the bound, reporting the whole buffer leaves grant == used and
 *      granted_bytes == every grant; release returns the counters to the dummies
 *   D1 [defect] stale bound (hysteresis skipped the recompute when areas left): the acquire grants auto_target/n,
 *      reporting the buffer shrinks area->grant_bytes to the stale bound and takes the difference out of
 *      granted_bytes while the buffer stays allocated -- granted_bytes understates live work memory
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
extern bool workmem_area_add_used (workmem_area_t * area, int64_t delta_bytes);

/* fakes for runtime_memory.c: no untunable bytes, no pressure, no per-query account */
bool rtmem_is_under_pressure (void) { return false; }
int64_t rtmem_get_untunable_bytes (void) { return 0; }
void rtmem_account_ref (rtmem_query_account_t *) { }
void rtmem_account_unref (rtmem_query_account_t *) { }
void rtmem_account_add_tunable (rtmem_query_account_t *, int64_t) { }
void rtmem_account_tunable_delta (int64_t) { }
void rtmem_check_pressure_hook (void) { }
void rtmem_check_pressure_hook_account (rtmem_query_account_t *) { }

extern void wm_fb_set_cfg (size_t target, int policy, bool initialized);
extern void wm_fb_reset (void);
extern int64_t wm_fb_granted (void);
extern size_t wm_fb_bound (void);

static const size_t KiB = 1024;
static const size_t MiB = 1024 * 1024;
static const size_t PAGE = 16 * KiB;
enum { AUTO = 0 };

/* sort_listfile: floor 4 pages, ceiling tot_buffers pages, buffer = grant rounded down to pages */
static size_t
sort_like_acquire_and_alloc (workmem_area_t * a, size_t ceiling_pages, size_t * buf_bytes)
{
  size_t grant = workmem_area_acquire (a, false, 4 * PAGE, ceiling_pages * PAGE, NULL);
  size_t pages = grant / PAGE;
  if (pages < 4)
    {
      pages = 4;
    }
  if (pages > ceiling_pages)
    {
      pages = ceiling_pages;
    }
  *buf_bytes = pages * PAGE;
  (void) workmem_area_add_used (a, (int64_t) * buf_bytes);	/* what workmem_buf_alloc does */
  return grant;
}

TEST_CASE ("C1 [contract] fresh bound: the sort grant stays at the buffer size and granted_bytes counts it")
{
  wm_fb_reset ();
  wm_fb_set_cfg (64 * MiB, AUTO, true);
  workmem_area_t d[9];
  for (int i = 0; i < 9; i++)
    {
      (void) workmem_area_acquire (&d[i], false, 0, 1 * MiB, NULL);
    }
  int64_t dummies = wm_fb_granted ();
  REQUIRE (dummies == (int64_t) (9 * MiB));

  workmem_area_t s;
  size_t buf = 0;
  size_t grant = sort_like_acquire_and_alloc (&s, 512, &buf);	/* sort_buffer_size 8M */
  CHECK (s.grant_bytes == grant);
  CHECK (s.grant_bytes >= buf);
  CHECK (wm_fb_granted () == dummies + (int64_t) grant);

  workmem_area_release (&s);
  CHECK (wm_fb_granted () == dummies);
  for (int i = 0; i < 9; i++)
    {
      workmem_area_release (&d[i]);
    }
  CHECK (wm_fb_granted () == 0);
}

TEST_CASE ("D1 [defect] stale bound: reporting the sort buffer shrinks its grant under the live buffer (PASS = defect present)")
{
  wm_fb_reset ();
  wm_fb_set_cfg (64 * MiB, AUTO, true);
  workmem_area_t d[10];
  for (int i = 0; i < 10; i++)
    {
      (void) workmem_area_acquire (&d[i], false, 0, 1 * MiB, NULL);
    }
  /* three areas leave; 10 -> 7 stays inside the hysteresis (da * 4 < prev_a), the bound is still that of 9 areas */
  workmem_area_release (&d[9]);
  workmem_area_release (&d[8]);
  workmem_area_release (&d[7]);
  size_t stale_bound = wm_fb_bound ();
  CHECK (stale_bound == (64 * MiB) / 9);
  int64_t dummies = wm_fb_granted ();
  REQUIRE (dummies == (int64_t) (7 * MiB));

  workmem_area_t s;
  size_t buf = 0;
  size_t grant = sort_like_acquire_and_alloc (&s, 512, &buf);	/* sort_buffer_size 8M */
  INFO ("grant " << grant << " buffer " << buf << " area grant after report " << s.grant_bytes << " bound "
	<< wm_fb_bound () << " granted_bytes " << wm_fb_granted ());
  CHECK (grant == 8 * MiB);	/* auto_target / 8, capped at the 8 MiB ceiling */
  CHECK (buf == 8 * MiB);
  CHECK (s.grant_bytes < buf);	/* the grant shrank below the buffer the sort keeps */
  CHECK (wm_fb_granted () < dummies + (int64_t) buf);	/* the global reservation understates live memory */
  CHECK (dummies + (int64_t) buf - wm_fb_granted () == (int64_t) (buf - stale_bound));

  workmem_area_release (&s);
  CHECK (wm_fb_granted () == dummies);
  for (int i = 0; i < 7; i++)
    {
      workmem_area_release (&d[i]);
    }
  CHECK (wm_fb_granted () == 0);
}
