/* ---- memory_context.row_coalesce hooks: the pool's state, reached from the test (same TU) ---- */
INT64
memctx_hook_refusals (void)
{
  INT64 n;

  pthread_mutex_lock (&memctx_Backend_lock);
  n = memctx_Pool.refusals;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}

/* free blocks of a kind and an order, whatever their pages are */
int
memctx_hook_free_blocks (int kind, int order)
{
  const MEMCTX_HEAD *head;
  int list, n = 0;

  pthread_mutex_lock (&memctx_Backend_lock);
  for (list = 0; list < MEMCTX_FREE_LISTS; list++)
    {
      for (head = memctx_Pool.free_blocks[kind - 1][list][order]; head != NULL; head = head->free_next)
	{
	  n++;
	}
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}
