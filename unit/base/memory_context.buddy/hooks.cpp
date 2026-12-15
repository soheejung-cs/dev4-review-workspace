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
memctx_hook_retired_units (void)
{
  const MEMCTX_UNIT *unit;
  int n = 0;

  pthread_mutex_lock (&memctx_Backend_lock);
  for (unit = memctx_Pool.retired_units; unit != NULL; unit = unit->next_retired)
    {
      n++;
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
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
 *   - the counters agree with the tables: a segment's free pages, the pool's free and resident pages, mapped pages
 */
const char *
memctx_hook_pool_check (void)
{
  const char *bad = NULL;
  size_t free_pages = 0, resident = 0, mapped = 0;
  int counted[MEMCTX_CACHE_KINDS][MEMCTX_FREE_LISTS][MEMCTX_MAX_ORDER + 1];
  const MEMCTX_SEGMENT *seg;
  int k, list, order;

  memset (counted, 0, sizeof (counted));
  pthread_mutex_lock (&memctx_Backend_lock);
#define BAD(msg) do { bad = (msg); goto done; } while (0)
  for (seg = memctx_Pool.segments; seg != NULL; seg = seg->next)
    {
      size_t seg_free = 0, u;

      mapped += seg->npages;
      if (seg->next != NULL && seg->next->prev != seg)
	{
	  BAD ("segment list links");
	}
      if (((uintptr_t) seg->base & (MEMCTX_UNIT_SIZE - 1)) != 0)
	{
	  BAD ("segment not aligned to 1 MiB");
	}
      if (seg->dedicated)
	{
	  const MEMCTX_UNIT *first = memctx_unit_of (seg->base);
	  const int want = (seg->dedicated_free ? MEMCTX_PAGE_FREE : MEMCTX_PAGE_HEAD) | MEMCTX_ORDER_DEDICATED;

	  if (first == NULL || first->base != (uintptr_t) seg->base || first->seg != seg)
	    {
	      BAD ("dedicated segment's first unit");
	    }
	  if (memctx_page_get (first, 0) != want)
	    {
	      BAD ("dedicated segment's first page");
	    }
	  if (seg->dedicated_free && !seg->dedicated_gone)
	    {
	      resident += seg->npages;
	    }
	  continue;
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
	  if (unit->row != ((seg->kind == MEMCTX_ROW) ? MEMCTX_PAGE_ROW : 0))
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

	      if ((unit->page[i] & MEMCTX_PAGE_ROW) != unit->row)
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
      free_pages += seg_free;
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
  if (mapped != memctx_Pool.mapped_pages)
    {
      BAD ("pool mapped pages");
    }
#undef BAD
done:
  pthread_mutex_unlock (&memctx_Backend_lock);
  return bad;
}
