/*
 * CBRD-28848 phase 2 -- the hash list scan's table on a closed arena (src/base/memory_hash.c mht_create_hls /
 * mht_hls_alloc / mht_destroy_hls, with src/base/memory_context.c; server mode).
 *
 *   H1 [contract] with the execution context as parent: the table takes a closed arena under it, its slot array is a
 *      zeroed large chunk of that context, entries are bumped from it (16 byte aligned, inside the range), an entry
 *      above memctx_bypass_size takes a large chunk; put/get see every entry; destroy deletes the context at once
 *      (the thread's live contexts and bytes back to the parent's)
 *   H2 [contract] a destroy after the execution ended (its context deleted, another one running) leaves the
 *      context alone: no use of the deleted context, the header freed, nothing counted twice
 *
 * Real code: memory_context.c (TU), memory_hash.c (extra TU).  Faked: memctx_get_thread_state (thread_local),
 * memctx_check_failed (counts), memctx_debug_log_bypass (no log).  The obstack and er_set are stubs (not reached).
 */
#include "catch.hpp"

#include "memory_context.h"
#include "memory_hash.h"
#include "error_code.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

static thread_local MEMCTX_THREAD tl_state;

MEMCTX_THREAD *
memctx_get_thread_state (cubthread::entry *)
{
  return &tl_state;
}

static std::atomic<int> g_check_failed {0};
static std::string g_last_check;

void
memctx_check_failed (const char *what, const void *)
{
  g_check_failed++;
  g_last_check = what;
}

void
memctx_debug_log_bypass (INT64, size_t)
{
}

static const size_t MIB = (size_t) 1024 * 1024;

static void
backend ()
{
  static const MEMCTX_CONFIG config = { true, (size_t) 256 * MIB, (size_t) 256 * 1024, MIB };
  static bool once = (memctx_initialize_backend (&config) == NO_ERROR);
  REQUIRE (once);
}

static MHT_HLS_ENTRY *
entry (MHT_HLS_TABLE * ht, size_t payload, unsigned char fill)
{
  MHT_HLS_ENTRY *e = (MHT_HLS_ENTRY *) mht_hls_alloc (ht, sizeof (MHT_HLS_ENTRY) + payload);

  if (e != nullptr)
    {
      memset (MHT_HLS_ENTRY_PAYLOAD (e), fill, payload);
    }
  return e;
}

/* whether an address lies in an ARENA segment: its page says so, nothing of the address is read */
static bool
is_arena_ptr (const void *p)
{
  const int page = memctx_ptr_page (p);
  return page != MEMCTX_PAGE_OUTSIDE && (page & MEMCTX_PAGE_ARENA) != 0;
}

TEST_CASE ("H1 the table on a closed arena under the execution's context", "[contract]")
{
  backend ();
  MEMCTX exec;
  REQUIRE (memctx_init (&exec, nullptr, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec;
  const int live0 = tl_state.live_contexts;
  const size_t bytes0 = tl_state.mem_allocated;

  MHT_HLS_TABLE *ht = mht_create_hls ("Hash List Scan", 100000, NULL, NULL, &exec);
  REQUIRE (ht != nullptr);
  REQUIRE (ht->memctx != nullptr);
  CHECK (ht->memctx->kind == MEMCTX_ARENA);
  CHECK (ht->memctx->parent == &exec);
  CHECK (ht->heap_id == 0);
  CHECK (tl_state.live_contexts == live0 + 1);
  /* the slot array: a zeroed large chunk of the table's context -- a block of the backend's own (no malloc), from a
   * GENERAL segment though the context is an ARENA one, the array at the block's first byte */
  CHECK (memctx_owns_ptr (ht->table));
  CHECK (!is_arena_ptr (ht->table));
  CHECK (((uintptr_t) ht->table % MEMCTX_PAGE_SIZE) == 0);
  CHECK (ht->memctx->large_blocks != nullptr);
  size_t nonempty = 0;
  for (unsigned int i = 0; i < ht->size; i++)
    {
      nonempty += (ht->table[i].entry != nullptr || ht->table[i].hash != 0);
    }
  CHECK (nonempty == 0);
  CHECK (memctx_mem_allocated (ht->memctx, false) >= (size_t) ht->size * sizeof (MHT_HLS_SLOT));

  /* entries: bumped from the arena; one above the bypass threshold takes a large chunk */
  unsigned int keys[200];
  for (int i = 0; i < 200; i++)
    {
      MHT_HLS_ENTRY *e = entry (ht, 40 + (i % 7) * 8, (unsigned char) i);
      REQUIRE (e != nullptr);
      CHECK (memctx_owns_ptr (e));
      CHECK (((uintptr_t) e % MEMCTX_ALIGN) == 0);
      keys[i] = 0x9e3779b9u * (unsigned) (i / 2 + 1);	/* two entries per hash: a chain */
      REQUIRE (mht_put_hls (ht, &keys[i], e) != nullptr);
    }
  MHT_HLS_ENTRY *big = entry (ht, 2 * MIB, 0x77);
  REQUIRE (big != nullptr);
  CHECK (memctx_owns_ptr (big));	/* a dedicated segment of the backend's, not malloc's */
  CHECK (!is_arena_ptr (big));
  REQUIRE (mht_put_hls (ht, &keys[0], big) != nullptr);

  MHT_HLS_ENTRY *last = nullptr, *e = mht_get_hls (ht, &keys[0], &last);
  int found = 0;
  bool big_seen = false;
  while (e != nullptr)
    {
      found++;
      big_seen |= (e == big);
      e = mht_get_next_hls (ht, &keys[0], &last);
    }
  CHECK (found == 3);
  CHECK (big_seen);
  CHECK (((unsigned char *) MHT_HLS_ENTRY_PAYLOAD (big))[2 * MIB - 1] == 0x77);

  mht_destroy_hls (ht);
  CHECK (tl_state.live_contexts == live0);
  CHECK (exec.first_child == nullptr);
  CHECK (memctx_mem_allocated (&exec, true) == memctx_mem_allocated (&exec, false));
  tl_state.query = nullptr;
  memctx_delete (&exec);
  CHECK (tl_state.mem_allocated == bytes0);
  CHECK (g_check_failed.load () == 0);
}

TEST_CASE ("H2 a destroy after its execution ended leaves the context alone", "[contract]")
{
  backend ();
  const size_t bytes0 = tl_state.mem_allocated;
  const int live0 = tl_state.live_contexts;
  MEMCTX exec1, exec2;
  REQUIRE (memctx_init (&exec1, nullptr, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec1;
  MHT_HLS_TABLE *ht = mht_create_hls ("Hash List Scan", 5000, NULL, NULL, &exec1);
  REQUIRE ((ht != nullptr && ht->memctx != nullptr));
  REQUIRE (entry (ht, 64, 1) != nullptr);
  REQUIRE (entry (ht, MIB + MIB / 4, 2) != nullptr);

  /* the execution ends without the scan's close: its delete takes the table's context, slots and entries */
  tl_state.query = nullptr;
  memctx_delete (&exec1);
  CHECK (tl_state.live_contexts == live0);
  CHECK (tl_state.mem_allocated == bytes0);

  /* the next execution runs on the same stack slot: a new serial, so the late destroy does not take it for its own */
  REQUIRE (memctx_init (&exec2, nullptr, "qexec_execute_query", MEMCTX_GENERAL, nullptr) == NO_ERROR);
  tl_state.query = &exec2;
  const int checks = g_check_failed.load ();
  mht_destroy_hls (ht);
  CHECK (g_check_failed.load () == checks);	/* nothing touched the deleted context */
  CHECK (tl_state.live_contexts == live0 + 1);	/* exec2 alone */
  CHECK (exec2.first_child == nullptr);
  tl_state.query = nullptr;
  memctx_delete (&exec2);
  CHECK (tl_state.mem_allocated == bytes0);
}
