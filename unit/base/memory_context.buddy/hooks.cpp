/* ---- memory_context.buddy hooks: the pool's state, reached from the test (same TU) ---- */
int
memctx_hook_list_count (int kind, int list, int order)
{
  const MEMCTX_HEAD *head;
  int n = 0;

  pthread_mutex_lock (&memctx_Backend_lock);
  for (head = memctx_Pool.free_blocks[kind - 1][list][order]; head != NULL; head = head->free_next)
    {
      n++;
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}

void
memctx_hook_set_cache_cap (size_t cap)
{
  memctx_Backend.cache_cap = cap;
}

INT64
memctx_hook_server_in_use_raw (void)
{
  return memctx_Server_in_use.value;
}

INT64
memctx_hook_server_cached_raw (void)
{
  return memctx_Server_cached.value;
}

int
memctx_hook_spare_units (void)
{
  const MEMCTX_UNIT *unit;
  int n = 0;

  pthread_mutex_lock (&memctx_Backend_lock);
  for (unit = memctx_Pool.spare_units; unit != NULL; unit = unit->next_spare)
    {
      n++;
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}

/* retired segments of a kind now: all of them, or the dedicated ones only */
int
memctx_hook_retired_count (int kind, bool dedicated_only)
{
  const MEMCTX_SEGMENT *seg;
  int n = 0;

  pthread_mutex_lock (&memctx_Backend_lock);
  for (seg = memctx_Pool.retired_first[kind - 1]; seg != NULL; seg = seg->next)
    {
      n += (!dedicated_only || seg->dedicated);
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}

int
memctx_hook_retired_dedicated_max (void)
{
  return MEMCTX_RETIRED_DEDICATED_MAX;
}

/* as if the server's purge task ran (1) or not (0): what memctx_thread_trim () looks at */
void
memctx_hook_set_purge_task (int on)
{
  MEMCTX_ATOMIC_STORE (&memctx_Purge_task_on, on);
}

/* blocks the test took from the pool itself are in no thread's count: what a purge took off the server's for them */
void
memctx_hook_server_cached_add (INT64 bytes)
{
  ATOMIC_INC_64 (&memctx_Server_cached.value, bytes);
}

/* the segment an address lies in, to tell segments apart (never followed) */
const void *
memctx_hook_segment_of (const void *ptr)
{
  const MEMCTX_UNIT *unit = memctx_unit_of (ptr);

  return (unit != NULL) ? unit->seg : NULL;
}

/* where a head's block starts, and the head of a block the caller holds */
char *
memctx_hook_head_addr (const MEMCTX_HEAD * head)
{
  return memctx_head_addr (head);
}

/*
 * The pool's invariants, checked from its own tables under its lock; NULL when they hold, else what does not:
 *   - every unit of a buddy segment is tiled by blocks, each aligned to its size: a held one (HEAD | order, then
 *     INNER | order) or a free one (its first page FREE / MIXED_* / RETURNED with the order, the others FREE or
 *     RETURNED with order 0, and the first page's state is what the pages say)
 *   - no free block's buddy is free in the same order (a put merges)
 *   - a free block is on the list of its kind, state and order, and the lists hold nothing else (counts agree, the
 *     links are consistent both ways)
 *   - the page map leads from every 1 MiB of a segment to its unit, whose base is that address
 *   - a dedicated segment nobody holds says so in its first page; a retired segment is on the retired list of its
 *     kind (linked both ways, the last one known), every page of its own units says DEAD with its kind's bit, and
 *     the page map still leads to those units
 *   - the counters agree with the tables: a segment's free pages, the pool's free, resident, mapped and retired
 *     pages, the retired dedicated segments of each kind (mapped pages only while no context holds a dedicated
 *     segment: a held one is on no list)
 */
const char *
memctx_hook_pool_check (void)
{
  const char *bad = NULL;
  size_t free_pages = 0, resident = 0, mapped = 0, retired = 0;
  int counted[MEMCTX_CACHE_KINDS][MEMCTX_FREE_LISTS][MEMCTX_MAX_ORDER + 1];
  const MEMCTX_SEGMENT *seg;
  int k, list, order, dedicated_free = 0;

  memset (counted, 0, sizeof (counted));
  pthread_mutex_lock (&memctx_Backend_lock);
#define BAD(msg) do { bad = (msg); goto done; } while (0)
  for (seg = memctx_Pool.segments; seg != NULL; seg = seg->next)
    {
      size_t seg_free = 0, seg_resident = 0, u;

      mapped += seg->npages;
      if (seg->next != NULL && seg->next->prev != seg)
	{
	  BAD ("segment list links");
	}
      if (((uintptr_t) seg->base & (MEMCTX_UNIT_SIZE - 1)) != 0)
	{
	  BAD ("segment not aligned to 1 MiB");
	}
      if (seg->dedicated || seg->state != MEMCTX_SEGMENT_MAPPED)
	{
	  BAD ("a segment on the list of mapped buddy segments that is not one");
	}
      if (seg->next != NULL && seg->next->base >= seg->base)
	{
	  BAD ("mapped buddy segments not from the highest address down");
	}
      if (seg->npages % MEMCTX_UNIT_PAGES != 0)
	{
	  BAD ("buddy segment not whole units");
	}
      for (u = 0; u < seg->npages / MEMCTX_UNIT_PAGES; u++)
	{
	  const char *addr = seg->base + (u << MEMCTX_UNIT_SHIFT);
	  const MEMCTX_UNIT *unit = memctx_unit_of (addr);
	  int i = 0;

	  if (unit == NULL || unit->base != (uintptr_t) addr || unit->seg != seg)
	    {
	      BAD ("page map does not lead to the unit");
	    }
	  if (unit->arena != ((seg->kind == MEMCTX_ARENA) ? MEMCTX_PAGE_ARENA : 0))
	    {
	      BAD ("unit kind bit");
	    }
	  while (i < MEMCTX_UNIT_PAGES)
	    {
	      const int page = memctx_page_get (unit, i);
	      const int state = page & MEMCTX_PAGE_STATE_MASK;
	      const int o = page & MEMCTX_PAGE_ORDER_MASK;
	      const int n = 1 << o;
	      int j, kept = 0;

	      if ((unit->page[i] & MEMCTX_PAGE_ARENA) != unit->arena)
		{
		  BAD ("page kind bit");
		}
	      if (o < MEMCTX_MIN_ORDER || o > MEMCTX_MAX_ORDER || (i & (n - 1)) != 0)
		{
		  BAD ("block order or alignment");
		}
	      if (state == MEMCTX_PAGE_HEAD)
		{
		  for (j = 1; j < n; j++)
		    {
		      if (memctx_page_get (unit, i + j) != (MEMCTX_PAGE_INNER | o))
			{
			  BAD ("held block's inner page");
			}
		    }
		}
	      else if (state >= MEMCTX_PAGE_FREE && state <= MEMCTX_PAGE_RETURNED)
		{
		  const MEMCTX_HEAD *head;
		  bool found = false;

		  kept = memctx_state_first_kept (state) ? 1 : 0;
		  for (j = 1; j < n; j++)
		    {
		      const int inner = memctx_page_get (unit, i + j);

		      if (inner != MEMCTX_PAGE_FREE && inner != MEMCTX_PAGE_RETURNED)
			{
			  BAD ("free block's inner page");
			}
		      kept += (inner == MEMCTX_PAGE_FREE);
		    }
		  if ((state == MEMCTX_PAGE_FREE && kept != n) || (state == MEMCTX_PAGE_RETURNED && kept != 0)
		      || ((state == MEMCTX_PAGE_MIXED_KEPT || state == MEMCTX_PAGE_MIXED_GONE) && (kept == 0 || kept == n)))
		    {
		      BAD ("free block's state does not say what its pages are");
		    }
		  if (o < MEMCTX_MAX_ORDER)
		    {
		      const int b = memctx_page_get (unit, i ^ n);
		      const int bs = b & MEMCTX_PAGE_STATE_MASK;

		      if ((b & MEMCTX_PAGE_ORDER_MASK) == o && bs >= MEMCTX_PAGE_FREE && bs <= MEMCTX_PAGE_RETURNED)
			{
			  BAD ("two free buddies of the same order");
			}
		    }
		  for (head = memctx_Pool.free_blocks[seg->kind - 1][memctx_free_list_of (state)][o]; head != NULL;
		       head = head->free_next)
		    {
		      if (head == &unit->head[i >> 1])
			{
			  found = true;
			  break;
			}
		    }
		  if (!found)
		    {
		      BAD ("free block not on its list");
		    }
		  counted[seg->kind - 1][memctx_free_list_of (state)][o]++;
		  seg_free += n;
		  seg_resident += kept;
		  resident += kept;
		}
	      else
		{
		  BAD ("a page that starts no block");
		}
	      i += n;
	    }
	}
      if (seg_free != seg->free_pages)
	{
	  BAD ("segment free pages");
	}
      if (seg_resident != seg->resident_pages)
	{
	  BAD ("segment resident pages");
	}
      free_pages += seg_free;
    }
  for (seg = memctx_Pool.dedicated_free; seg != NULL; seg = seg->next)
    {
      const MEMCTX_UNIT *first = memctx_unit_of (seg->base);

      if (!seg->dedicated || !seg->dedicated_free || seg->state != MEMCTX_SEGMENT_MAPPED)
	{
	  BAD ("a segment on the list of free dedicated segments that is not one");
	}
      if (seg->next != NULL && seg->next->prev != seg)
	{
	  BAD ("free dedicated list links");
	}
      if (first == NULL || first->base != (uintptr_t) seg->base || first->seg != seg)
	{
	  BAD ("dedicated segment's first unit");
	}
      if (memctx_page_get (first, 0) != (MEMCTX_PAGE_FREE | MEMCTX_ORDER_DEDICATED))
	{
	  BAD ("dedicated segment's first page");
	}
      mapped += seg->npages;
      resident += seg->npages;
      dedicated_free++;
    }
  for (k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      const MEMCTX_SEGMENT *prev = NULL;
      int dedicated = 0;

      for (seg = memctx_Pool.retired_first[k]; seg != NULL; prev = seg, seg = seg->next)
	{
	  const size_t nunits = (seg->npages + MEMCTX_UNIT_PAGES - 1) / MEMCTX_UNIT_PAGES;
	  const int row = (k + 1 == MEMCTX_ARENA) ? MEMCTX_PAGE_ARENA : 0;
	  size_t u;

	  if (seg->state != MEMCTX_SEGMENT_RETIRED || seg->kind != k + 1 || seg->prev != prev || seg->dedicated_free)
	    {
	      BAD ("retired list");
	    }
	  for (u = 0; u < nunits; u++)
	    {
	      const char *addr = seg->base + (u << MEMCTX_UNIT_SHIFT);
	      const MEMCTX_UNIT *unit = memctx_unit_of (addr);
	      const int npages = (u == nunits - 1 && seg->npages % MEMCTX_UNIT_PAGES != 0)
		? (int) (seg->npages % MEMCTX_UNIT_PAGES) : MEMCTX_UNIT_PAGES;
	      int i;

	      if (unit == NULL)
		{
		  BAD ("page map lost a retired segment's unit");
		}
	      if (unit == memctx_Pool.inside[k])
		{
		  continue;
		}
	      if (unit->seg != seg || ((!seg->dedicated || u == 0) && unit->base != (uintptr_t) addr))
		{
		  BAD ("retired segment's unit");
		}
	      for (i = 0; i < MEMCTX_UNIT_PAGES; i++)
		{
		  if (unit->page[i] != ((i < npages) ? (MEMCTX_PAGE_DEAD | row) : MEMCTX_PAGE_NONE))
		    {
		      BAD ("a page of a retired segment that does not say so");
		    }
		}
	      if (unit->head[0].owner != NULL)
		{
		  BAD ("retired segment's head names somebody");
		}
	    }
	  retired += seg->npages;
	  dedicated += seg->dedicated;
	}
      if (memctx_Pool.retired_last[k] != prev)
	{
	  BAD ("retired list's last");
	}
      if (dedicated != memctx_Pool.retired_dedicated[k])
	{
	  BAD ("retired dedicated count");
	}
      if (k + 1 == MEMCTX_GENERAL && dedicated > MEMCTX_RETIRED_DEDICATED_MAX)
	{
	  BAD ("more retired dedicated segments than the backend keeps");
	}
    }
  if (retired != memctx_Pool.retired_pages)
    {
      BAD ("pool retired pages");
    }
  for (k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      for (list = 0; list < MEMCTX_FREE_LISTS; list++)
	{
	  for (order = 0; order <= MEMCTX_MAX_ORDER; order++)
	    {
	      const MEMCTX_HEAD *head, *prev = NULL;
	      int n = 0;

	      for (head = memctx_Pool.free_blocks[k][list][order]; head != NULL; prev = head, head = head->free_next)
		{
		  if (head->free_prev != prev)
		    {
		      BAD ("free list back link");
		    }
		  n++;
		}
	      if (n != counted[k][list][order])
		{
		  BAD ("free list length");
		}
	    }
	}
    }
  if (free_pages != memctx_Pool.free_pages)
    {
      BAD ("pool free pages");
    }
  if (resident != memctx_Pool.resident_pages)
    {
      BAD ("pool resident pages");
    }
  if (memctx_Pool.resident_low > memctx_Pool.resident_pages)
    {
      BAD ("the period's least resident pages above what is resident now");
    }
  if (dedicated_free > memctx_Pool.dedicated_segments
      || (dedicated_free == memctx_Pool.dedicated_segments && mapped != memctx_Pool.mapped_pages)
      || mapped > memctx_Pool.mapped_pages)
    {
      BAD ("pool mapped pages");
    }
#undef BAD
done:
  pthread_mutex_unlock (&memctx_Backend_lock);
  return bad;
}
