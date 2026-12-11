/* ---- memory_context.api hooks: the range's free runs, reached from the test (same TU) ---- */
MEMCTX_BLOCK *
memctx_hook_global_get (int kind, uint32_t nslots)
{
  return memctx_global_get (kind, nslots);
}

void
memctx_hook_global_put (MEMCTX_BLOCK * blk, int kind, uint32_t nslots)
{
  blk->kind = (uint8_t) kind;
  blk->nslots = nslots;
  blk->magic = MEMCTX_BLOCK_MAGIC;
  memctx_global_put (blk);
}

bool
memctx_hook_coalesce (int kind)
{
  bool merged;

  pthread_mutex_lock (&memctx_Backend_lock);
  merged = memctx_coalesce (kind - 1);
  pthread_mutex_unlock (&memctx_Backend_lock);
  return merged;
}

int
memctx_hook_free_runs (int kind, uint32_t nslots)
{
  int n;

  pthread_mutex_lock (&memctx_Backend_lock);
  n = memctx_Backend.free_runs[kind - 1][(nslots <= MEMCTX_GLOBAL_EXACT_RUNS) ? nslots : 0].n;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return n;
}

size_t
memctx_hook_cache_cap (void)
{
  return memctx_Backend.cache_cap;
}

int
memctx_hook_state (void)
{
  return memctx_Backend.state;
}
