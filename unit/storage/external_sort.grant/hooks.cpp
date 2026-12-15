/* ---- external_sort.grant hooks: SORT_PARAM is this file's own ---- */

/*
 * sort_copy_sort_param () on a SORT_PARAM as sort_listfile () leaves it before its workers start: a buffer of
 * tot_buffers pages, counted.  Reports what the main SORT_PARAM's grant holds after the copy and how many of the
 * copies hold one, then frees everything as sort_listfile ()'s cleanup does.
 */
int
sort_hook_copy (THREAD_ENTRY * thread_p, int parallel_num, int tot_buffers, UINT64 * main_bytes, int *copies_held,
		int *tot_buffers_after)
{
  SORT_PARAM *main_param = (SORT_PARAM *) calloc (1, sizeof (SORT_PARAM));
  SORT_PARAM *px = (SORT_PARAM *) calloc (parallel_num, sizeof (SORT_PARAM));
  int error, i, j;

  main_param->tot_buffers = tot_buffers;
  main_param->internal_memory = (char *) malloc ((size_t) tot_buffers * (size_t) DB_PAGESIZE);
  main_param->ovc_n = -1;
  sort_count_buffers (thread_p, main_param, (UINT64) tot_buffers * (UINT64) DB_PAGESIZE);

  error = sort_copy_sort_param (thread_p, px, main_param, parallel_num);

  *main_bytes = main_param->mem_grant.held ? main_param->mem_grant.bytes : 0;
  *tot_buffers_after = main_param->tot_buffers;
  *copies_held = 0;
  for (i = 0; i < parallel_num; i++)
    {
      if (px[i].mem_grant.held)
	{
	  (*copies_held)++;
	}
      if (px[i].internal_memory != NULL)
	{
	  free (px[i].internal_memory);
	}
      for (j = 0; j < SORT_MAX_TOT_FILES; j++)
	{
	  if (px[i].file_contents[j].num_pages != NULL)
	    {
	      free (px[i].file_contents[j].num_pages);
	    }
	}
    }
  free (main_param->internal_memory);
  memctx_grant_release (thread_p, &main_param->mem_grant);
  free (px);
  free (main_param);
  return error;
}
