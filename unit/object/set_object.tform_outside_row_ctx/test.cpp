/*
 * CBRD-28848 phase 1 -- a collection unpacked at its first access never lands in a row context
 * (src/object/set_object.c set_tform_disk_set, SA_MODE, with real memory contexts and the real private heap).
 *
 * A collection read from a record or a list file keeps its disk image until set_get_setobj () first needs it;
 * set_tform_disk_set () then unpacks it (or_get_set (): the element array and blocks through db_private_alloc ()) and
 * the reference keeps the image.  A row's data filter can be that first access for a value the row does not own -- a
 * column of an outer row read by a correlated subquery's scan (`k = SOME (i.key_attrs)`): unpacked in the row
 * context, the image was rewound with the next row while the outer value still pointed to it (CTP
 * bug_bts_7769.sql, debug core: element 0x7f7f...).  The unpack must take the private heap whatever context is
 * current, and leave the current context as it found it.
 *
 *   S1  [contract] with a ROW context current: or_get_set () runs with no context current, its allocation is the
 *       private heap's (memctx_owns_ptr false), the reference keeps the image and drops the disk image, and the
 *       context is current again afterwards
 *   S2  [contract] an unpacked reference is not unpacked again (no call), the context untouched
 *   S3  [control] the hazard itself: the same allocation made with the row context current is the row context's and
 *       is gone (poisoned in a debug build, reused in any build) after the next rewind
 *
 * Real code: set_object.c (unit under test), memory_context.c, memory_alloc.c, lea_heap.c (+ malloc_2_8_3.c).
 * Faked: or_get_set () (the unpack: records the current context and allocates its image through db_private_alloc ()),
 * db_is_utility_thread () (false), db_on_server (1), prm_Def (use_system_malloc, er_log_debug: no).
 */
#include "catch.hpp"

#include "porting.h"
#include "customheaps.h"
#include "memory_alloc.h"
#include "memory_context.h"
#include "object_representation.h"
#include "set_object.h"
#include "system_parameter.h"
#include "error_code.h"

#include <cstring>

/* ---- fakes ---- */
bool
db_is_utility_thread ()
{
  return false;
}

unsigned int db_on_server = 1;

SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = { };
static bool
boot_params ()
{
  prm_Def[PRM_ID_USE_SYSTEM_MALLOC].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_USE_SYSTEM_MALLOC].value.v.b = false;
  prm_Def[PRM_ID_ER_LOG_DEBUG].datatype = PRM_BOOLEAN;
  prm_Def[PRM_ID_ER_LOG_DEBUG].value.v.b = false;
  return true;
}
static const bool params_booted = boot_params ();

static int g_unpacks = 0;
static MEMCTX *g_current_at_unpack = (MEMCTX *) 1;
static void *g_image = nullptr;

/* the unpack: its element storage comes from db_private_alloc (), as col_expand_array () / new_block () do */
setobj *
or_get_set (OR_BUF *, struct tp_domain *)
{
  g_unpacks++;
  g_current_at_unpack = memctx_Sa_thread.current;
  g_image = db_private_alloc (NULL, 256);
  if (g_image != nullptr)
    {
      memset (g_image, 0x5a, 256);
    }
  return (setobj *) g_image;
}

static void
setup ()
{
  /* enable, thread cache, bypass, no request context (MEMCTX_CONFIG lost its reserve size with the reserved range) */
  static const MEMCTX_CONFIG config = { true, (size_t) 256 << 10, (size_t) 1 << 20, false };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
  if (private_heap_id == 0)
    {
      private_heap_id = hl_register_lea_heap ();
    }
  REQUIRE (private_heap_id != 0);
  REQUIRE (memctx_Sa_thread.current == nullptr);
}

static char g_disk[64];

TEST_CASE ("S1 the unpack takes the private heap with a row context current", "[contract]")
{
  setup ();
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);

  DB_COLLECTION ref;
  memset (&ref, 0, sizeof (ref));
  ref.disk_set = g_disk;	/* a disk image the reference does not own (read from a record) */
  ref.disk_size = (int) sizeof (g_disk);
  ref.need_clear = false;
  ref.ref_count = 1;
  COL *col = nullptr;
  g_unpacks = 0;
  CHECK (set_tform_disk_set (&ref, &col) == NO_ERROR);

  CHECK (g_unpacks == 1);
  CHECK (g_current_at_unpack == nullptr);	/* no context current while the image is made */
  REQUIRE (g_image != nullptr);
  CHECK_FALSE (memctx_owns_ptr (g_image));	/* the private heap's */
  CHECK (col == (COL *) g_image);
  CHECK (ref.set == (COL *) g_image);
  CHECK (ref.disk_set == nullptr);
  CHECK (memctx_Sa_thread.current == row);	/* the window goes on as it was */

  /* the next row's rewind leaves the reference's image alone */
  memctx_reset (row);
  unsigned char *b = (unsigned char *) g_image;
  CHECK ((b[0] == 0x5a && b[255] == 0x5a));

  CHECK (memctx_thread_switch (&memctx_Sa_thread, saved) == row);
  db_private_free (NULL, g_image);
  g_image = nullptr;
  memctx_delete (row);
  memctx_thread_trim (&memctx_Sa_thread);
  CHECK (memctx_Sa_thread.live_contexts == 0);
}

TEST_CASE ("S2 an unpacked reference is not unpacked again", "[contract]")
{
  setup ();
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);
  DB_COLLECTION ref;
  memset (&ref, 0, sizeof (ref));
  COL held;
  ref.set = &held;
  COL *col = nullptr;
  g_unpacks = 0;
  CHECK (set_tform_disk_set (&ref, &col) == NO_ERROR);
  CHECK (g_unpacks == 0);
  CHECK (col == &held);
  CHECK (memctx_Sa_thread.current == row);
  CHECK (memctx_thread_switch (&memctx_Sa_thread, saved) == row);
  memctx_delete (row);
}

TEST_CASE ("S3 control: an allocation made in the window is the row context's", "[control]")
{
  setup ();
  MEMCTX *row = memctx_create (nullptr, "scan_row", MEMCTX_ROW, nullptr);
  REQUIRE (row != nullptr);
  MEMCTX *saved = memctx_thread_switch (&memctx_Sa_thread, row);
  (void) memctx_alloc (row, 16);	/* the row's first value: the keeper block */
  void *p = db_private_alloc (NULL, 256);
  REQUIRE (p != nullptr);
  CHECK (memctx_owns_ptr (p));
  CHECK (memctx_ptr_context (&memctx_Sa_thread, p) == row);
  memset (p, 0x5a, 256);
  memctx_reset (row);
  /* the rewind hands the same bytes to the next row's values */
  (void) memctx_alloc (row, 16);
  void *r = db_private_alloc (NULL, 256);
  CHECK (r == p);
  CHECK (memctx_thread_switch (&memctx_Sa_thread, saved) == row);
  memctx_delete (row);
}
