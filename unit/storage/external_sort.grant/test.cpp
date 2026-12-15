/*
 * CBRD-28848 (PR#9229 review, table item 11) -- the external sort's buffers in the server's work memory
 * (src/storage/external_sort.c): sort_listfile () takes a grant for its buffer once it has it and releases it where
 * it ends, on every way out.
 *
 *   X1  [contract] a sort whose input ends at once: while its input is read the grant is held, at the buffer's size
 *       (sort_buffer_pages x the page size, or the input's estimate when that is smaller, 4 pages at least), never
 *       cut (floor == ceiling); when sort_listfile () returns it is released, once
 *   X2  [contract] the input fails (an error, an interrupt: the get function returns SORT_ERROR_OCCURRED): the error
 *       comes back and the grant is released, once
 *   X3  [contract] the output fails after the input was read (the put function returns an error): released, once
 *   X4  [contract] a parallel sort's workers: sort_copy_sort_param () copies the main SORT_PARAM into each worker's,
 *       and the copies hold no grant (a copy that looked held would be released by nobody, or twice); the main
 *       grant then counts every buffer -- (workers + 1) x the buffer, at the 8 pages a parallel sort has at least
 *
 * Real code: external_sort.c (TU; hooks.cpp reaches SORT_PARAM).  Faked: the grant API (memctx_grant_acquire (),
 * memctx_grant_release (): they record the calls and keep the sum of what is held), er_set () and er_errid () (the
 * last error), db_private_alloc () and db_private_free () (malloc), qfile_sort_nk_key_info () (no normalized key), file_find_nth_cursor_reset (), prm_Def (sort_buffer_pages 128), the page size globals (16 KiB),
 * cuberr::context::get_thread_local_context () (X4: the address is stored only).  The sorts run with
 * SORT_GROUP_BY and no parallel argument: one thread (sort_check_parallelism ()).
 */
#include "catch.hpp"

#include "external_sort.h"
#include "error_code.h"
#include "error_manager.h"
#include "error_context.hpp"
#include "file_manager.h"
#include "memory_alloc.h"
#include "memory_context.h"
#include "storage_common.h"
#include "system_parameter.h"
#include "thread_entry.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

/* ---- fakes ---- */
static int g_acquires = 0;
static int g_releases = 0;		/* releases of a grant that was held */
static int64_t g_held_bytes = 0;	/* the sum of what the grants alive hold */
static uint64_t g_last_ceiling = 0, g_last_floor = 0;
static cubthread::entry *g_acquire_thread = nullptr, *g_release_thread = nullptr;

void
memctx_grant_release (cubthread::entry * thread_p, MEMCTX_GRANT * grant)
{
  if (!grant->held)
    {
      return;
    }
  g_releases++;
  g_release_thread = thread_p;
  g_held_bytes -= (int64_t) grant->bytes;
  memset (grant, 0, sizeof (*grant));
}

uint64_t
memctx_grant_acquire (cubthread::entry * thread_p, MEMCTX_GRANT * grant, uint64_t ceiling, uint64_t floor)
{
  if (grant->held)
    {
      memctx_grant_release (thread_p, grant);
      g_releases--;		/* replaced, not given up: the cases count the final releases */
    }
  g_acquires++;
  g_acquire_thread = thread_p;
  g_last_ceiling = ceiling;
  g_last_floor = floor;
  memset (grant, 0, sizeof (*grant));
  grant->bytes = ceiling;
  grant->held = true;
  g_held_bytes += (int64_t) ceiling;
  return ceiling;
}

static int g_last_error = NO_ERROR;
static int g_last_error_line = 0;

void
er_set (int, const char *, const int line_no, int err_id, int, ...)
{
  g_last_error = err_id;
  g_last_error_line = line_no;
}

int
er_errid (void)
{
  return g_last_error;
}

/* the run sort's stack (sort_run_sort ()) */
#if !defined (NDEBUG)
void *
db_private_alloc_debug (THREAD_ENTRY *, size_t size, bool, const char *, int)
{
  return malloc (size);
}

void
db_private_free_debug (THREAD_ENTRY *, void *ptr, bool, const char *, int)
{
  free (ptr);
}
#else /* NDEBUG */
void *
db_private_alloc_release (THREAD_ENTRY *, size_t size, bool)
{
  return malloc (size);
}

void
db_private_free_release (THREAD_ENTRY *, void *ptr, bool)
{
  free (ptr);
}
#endif /* NDEBUG */

SORTKEY_INFO *
qfile_sort_nk_key_info (SORT_CMP_FUNC *, void *)
{
  return nullptr;
}

void
file_find_nth_cursor_reset (FILE_FIND_NTH_CURSOR *)
{
}

static const int PAGE = 16 * 1024;
static const int SORT_BUFFER_PAGES = 128;

PGLENGTH db_Io_page_size = (PGLENGTH) PAGE;
PGLENGTH db_User_page_size = (PGLENGTH) PAGE;	/* DB_PAGESIZE */

SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };
static bool
boot_params ()
{
  prm_Def[PRM_ID_SR_NBUFFERS].datatype = PRM_INTEGER;
  prm_Def[PRM_ID_SR_NBUFFERS].value.v.i = SORT_BUFFER_PAGES;
  prm_Def[PRM_ID_ER_LOG_TDE].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_ER_LOG_TDE].value.v.b = false;
  return true;
}
static const bool params_booted = boot_params ();

alignas (64) static unsigned char g_context_bytes[sizeof (cuberr::context)];

cuberr::context &
cuberr::context::get_thread_local_context (void)
{
  return *reinterpret_cast<cuberr::context *> (g_context_bytes);
}

alignas (64) static unsigned char g_entry_bytes[sizeof (cubthread::entry)];

static cubthread::entry *
entry_p ()
{
  return reinterpret_cast<cubthread::entry *> (g_entry_bytes);
}

/* ---- hooks (hooks.cpp) ---- */
int sort_hook_copy (THREAD_ENTRY * thread_p, int parallel_num, int tot_buffers, UINT64 * main_bytes, int *copies_held,
		    int *tot_buffers_after);

/* ---- the sort's callbacks ---- */
struct sort_io
{
  int rows_left;		/* the input: this many records of one int, then the end */
  bool fail_get;
  bool fail_put;
  int gets, puts;
  int64_t held_at_get;		/* what the grants held when the input was read */
  int acquires_at_get, releases_at_get;
  uint64_t ceiling_at_get, floor_at_get;
};

static SORT_STATUS
get_next (THREAD_ENTRY *, RECDES * recdes, void *arg)
{
  sort_io *io = (sort_io *) arg;

  io->gets++;
  io->held_at_get = g_held_bytes;
  io->acquires_at_get = g_acquires;
  io->releases_at_get = g_releases;
  io->ceiling_at_get = g_last_ceiling;
  io->floor_at_get = g_last_floor;
  if (io->fail_get)
    {
      /* as a get function that was interrupted leaves it: the error set, the status returned */
      g_last_error = ER_INTERRUPTED;
      return SORT_ERROR_OCCURRED;
    }
  if (io->rows_left <= 0)
    {
      return SORT_NOMORE_RECS;
    }
  io->rows_left--;
  /* a SORT_REC: its next link, then the key */
  memset (recdes->data, 0, sizeof (SORT_REC));
  recdes->length = (int) sizeof (SORT_REC);
  return SORT_SUCCESS;
}

static int
put_next (THREAD_ENTRY *, const RECDES *, void *arg)
{
  sort_io *io = (sort_io *) arg;

  io->puts++;
  return io->fail_put ? ER_FAILED : NO_ERROR;
}

static int
compare (const void *, const void *, void *)
{
  return 0;
}

static int
run_sort (sort_io * io, int est_pages)
{
  memset (g_entry_bytes, 0, sizeof (g_entry_bytes));
  g_acquires = g_releases = 0;
  g_acquire_thread = g_release_thread = nullptr;
  g_last_error = NO_ERROR;
  return sort_listfile (entry_p (), NULL_VOLID, est_pages, &get_next, io, &put_next, io, &compare, nullptr, SORT_DUP,
			-1, false, SORT_GROUP_BY, nullptr);
}

TEST_CASE ("X1 the buffer is counted while the sort runs and given back at its end", "[contract]")
{
  REQUIRE (g_held_bytes == 0);
  /* no estimate: sort_buffer_pages */
  sort_io io = { };
  const int rc = run_sort (&io, 0);
  INFO ("er_set: " << g_last_error << " at line " << g_last_error_line);
  REQUIRE (rc == NO_ERROR);
  CHECK (io.gets == 1);
  CHECK (io.acquires_at_get == 1);
  CHECK (io.releases_at_get == 0);
  CHECK (io.held_at_get == (int64_t) SORT_BUFFER_PAGES * PAGE);
  CHECK (io.ceiling_at_get == io.floor_at_get);	/* never cut: the buffer's size is not the grant's to decide */
  CHECK (g_acquires == 1);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);
  CHECK (g_release_thread == g_acquire_thread);

  /* a small input: its estimate (with the 10% and the 2 pages added), 4 pages at least */
  sort_io small = { };
  REQUIRE (run_sort (&small, 10) == NO_ERROR);
  CHECK (small.held_at_get == (int64_t) 12 * PAGE);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);
  sort_io tiny = { };
  REQUIRE (run_sort (&tiny, 1) == NO_ERROR);
  CHECK (tiny.held_at_get == (int64_t) 4 * PAGE);
  CHECK (g_held_bytes == 0);
  /* a large input: capped at sort_buffer_pages */
  sort_io large = { };
  REQUIRE (run_sort (&large, 100000) == NO_ERROR);
  CHECK (large.held_at_get == (int64_t) SORT_BUFFER_PAGES * PAGE);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);

  /* records go through: the same account */
  sort_io rows = { };
  rows.rows_left = 3;
  REQUIRE (run_sort (&rows, 0) == NO_ERROR);
  CHECK (rows.gets == 4);
  CHECK (rows.puts >= 1);	/* equal records are chained and put by their first */
  CHECK (rows.acquires_at_get == 1);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);
}

TEST_CASE ("X2 an input that fails gives the buffer's grant back", "[contract]")
{
  REQUIRE (g_held_bytes == 0);
  sort_io io = { };
  io.fail_get = true;
  CHECK (run_sort (&io, 0) == ER_INTERRUPTED);
  CHECK (io.held_at_get == (int64_t) SORT_BUFFER_PAGES * PAGE);
  CHECK (g_acquires == 1);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);
  CHECK (g_release_thread == g_acquire_thread);
}

TEST_CASE ("X3 an output that fails gives the buffer's grant back", "[contract]")
{
  REQUIRE (g_held_bytes == 0);
  sort_io io = { };
  io.rows_left = 2;
  io.fail_put = true;
  CHECK (run_sort (&io, 0) != NO_ERROR);
  CHECK (io.puts == 1);
  CHECK (g_acquires == 1);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);
}

TEST_CASE ("X4 the workers' copies hold no grant, the main one counts every buffer", "[contract]")
{
  REQUIRE (g_held_bytes == 0);
  memset (g_entry_bytes, 0, sizeof (g_entry_bytes));
  UINT64 main_bytes = 0;
  int copies_held = -1, tot_buffers = 0;

  g_releases = 0;
  REQUIRE (sort_hook_copy (entry_p (), 4, SORT_BUFFER_PAGES, &main_bytes, &copies_held, &tot_buffers) == NO_ERROR);
  CHECK (copies_held == 0);
  CHECK (tot_buffers == SORT_BUFFER_PAGES);
  CHECK (main_bytes == (UINT64) 5 * SORT_BUFFER_PAGES * PAGE);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);

  /* a buffer under 8 pages grows to 8 for a parallel sort: counted as allocated */
  g_releases = 0;
  REQUIRE (sort_hook_copy (entry_p (), 2, 4, &main_bytes, &copies_held, &tot_buffers) == NO_ERROR);
  CHECK (copies_held == 0);
  CHECK (tot_buffers == 8);
  CHECK (main_bytes == (UINT64) 3 * 8 * PAGE);
  CHECK (g_releases == 1);
  CHECK (g_held_bytes == 0);
}
