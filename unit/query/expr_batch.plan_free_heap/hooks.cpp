/* unitseam appendix for src/query/expr_batch.c: a page batch plan with a context, its arrays put where the build puts
 * them (eb_plan_alloc (), eb_grow ()), and its free */

void *
unitseam_plan_new (MEMCTX * query)
{
  MEMCTX *ctx = memctx_create (query, "expr_batch_plan", MEMCTX_GENERAL, NULL);
  EXPR_BATCH_PLAN *plan;

  if (ctx == NULL)
    {
      return NULL;
    }
  plan = (EXPR_BATCH_PLAN *) memctx_alloc (ctx, sizeof (EXPR_BATCH_PLAN));
  if (plan == NULL)
    {
      memctx_delete (ctx);
      return NULL;
    }
  memset (plan, 0, sizeof (*plan));
  plan->ctx = ctx;
  return plan;
}

/* vecs grown by eb_grow () through n_vecs elements (from the context, then moved by db_private_realloc () once past
 * memctx_bypass_size); every other array from eb_plan_alloc () at `bytes`; a second representation's arrays small
 * (the context's) */
int
unitseam_plan_fill (void *p, int n_vecs, size_t bytes)
{
  EXPR_BATCH_PLAN *plan = (EXPR_BATCH_PLAN *) p;
  EB_BUILD b;
  int cap = 0, n;

  memset (&b, 0, sizeof (b));
  b.thread_p = NULL;
  b.plan = plan;
  for (n = 0; n < n_vecs; n++)
    {
      if (eb_grow (&b, (void **) &plan->vecs, &cap, n, sizeof (EB_VEC)) != NO_ERROR)
	{
	  return -1;
	}
    }
  plan->vsrc = (EB_VEC_SRC *) eb_plan_alloc (NULL, plan, bytes);
  plan->lsrc = (EB_LEAF_SRC *) eb_plan_alloc (NULL, plan, bytes);
  plan->cols = (EB_COL *) eb_plan_alloc (NULL, plan, bytes);
  plan->steps = (EB_STEP *) eb_plan_alloc (NULL, plan, bytes);
  plan->leaves = (EB_LEAF *) eb_plan_alloc (NULL, plan, bytes);
  plan->kid_leaf = (int *) eb_plan_alloc (NULL, plan, bytes);
  plan->aggs = (EB_AGG *) eb_plan_alloc (NULL, plan, bytes);
  plan->keys = (EB_KEY *) eb_plan_alloc (NULL, plan, bytes);
  plan->shared = (EB_SHARE *) eb_plan_alloc (NULL, plan, bytes);
  plan->proj = (EB_PROJ *) eb_plan_alloc (NULL, plan, bytes);
  plan->hbuild_keys = (EB_RTF_KEY *) eb_plan_alloc (NULL, plan, bytes);
  plan->hbuild_cols = (EB_HBUILD_COL *) eb_plan_alloc (NULL, plan, bytes);
  plan->reprs[0].cols = (EB_LOC *) eb_plan_alloc (NULL, plan, bytes);
  plan->reprs[0].keys = (EB_LOC *) eb_plan_alloc (NULL, plan, bytes);
  plan->reprs[1].cols = (EB_LOC *) eb_plan_alloc (NULL, plan, 64);
  plan->reprs[1].keys = (EB_LOC *) eb_plan_alloc (NULL, plan, 64);
  return 0;
}

/* how many of the plan's arrays are not the context's (the private heap's), and how many are */
void
unitseam_plan_count (void *p, int *heap, int *ctx)
{
  EXPR_BATCH_PLAN *plan = (EXPR_BATCH_PLAN *) p;
  void *arr[] = {
    plan->vecs, plan->vsrc, plan->lsrc, plan->cols, plan->steps, plan->leaves, plan->kid_leaf, plan->aggs, plan->keys,
    plan->shared, plan->proj, plan->hbuild_keys, plan->hbuild_cols, plan->reprs[0].cols, plan->reprs[0].keys,
    plan->reprs[1].cols, plan->reprs[1].keys
  };
  size_t i;

  *heap = *ctx = 0;
  for (i = 0; i < sizeof (arr) / sizeof (arr[0]); i++)
    {
      if (arr[i] == NULL)
	{
	  continue;
	}
      if (memctx_owns_ptr (arr[i]))
	{
	  (*ctx)++;
	}
      else
	{
	  (*heap)++;
	}
    }
}

void
unitseam_plan_free (void *p)
{
  expr_batch_plan_free (NULL, (EXPR_BATCH_PLAN *) p);
}

/* the plan's context filled up to its last byte for every size class: with no free block left and no segment to come
 * its next request is refused.  true when a request of 16 bytes is refused in the end */
bool
unitseam_plan_ctx_fill (void *p)
{
  EXPR_BATCH_PLAN *plan = (EXPR_BATCH_PLAN *) p;
  size_t size;

  for (size = 4096; size >= 16; size /= 2)
    {
      while (memctx_alloc (plan->ctx, size) != NULL)
	{
	}
    }
  return memctx_alloc (plan->ctx, 16) == NULL;
}

/* the plan's arrays (unitseam_plan_count ()'s list), for the caller to look where they went */
int
unitseam_plan_arrays (void *p, void **out, int max)
{
  EXPR_BATCH_PLAN *plan = (EXPR_BATCH_PLAN *) p;
  void *arr[] = {
    plan->vecs, plan->vsrc, plan->lsrc, plan->cols, plan->steps, plan->leaves, plan->kid_leaf, plan->aggs, plan->keys,
    plan->shared, plan->proj, plan->hbuild_keys, plan->hbuild_cols, plan->reprs[0].cols, plan->reprs[0].keys,
    plan->reprs[1].cols, plan->reprs[1].keys
  };
  int n = (int) (sizeof (arr) / sizeof (arr[0]));
  int i;

  for (i = 0; i < n && i < max; i++)
    {
      out[i] = arr[i];
    }
  return i;
}

/* a line of the plan's arena (eb_arena_alloc ()); *from_obstack: the plan has an obstack after it */
void *
unitseam_plan_arena_line (void *p, size_t bytes, bool *from_obstack, bool *has_arena_ctx)
{
  EXPR_BATCH_PLAN *plan = (EXPR_BATCH_PLAN *) p;
  void *line = eb_arena_alloc (plan, bytes);

  *from_obstack = (plan->arena != 0);
  *has_arena_ctx = (plan->arena_ctx != NULL);
  return line;
}
