/* appended to src/optimizer/histogram/histogram_sampler_sr.cpp (SERVER_MODE): the CBRD-29137 pieces live in an
 * anonymous namespace (extract<std::string>, build_blob<std::string>, estimate_ndv_from_grouped, col_collector_t);
 * these wrappers reach them. At a base without CBRD-29137 the wrappers report "not built" (-1 / NULL). */
#if defined (HISTOGRAM_MAX_SAMPLE_VALUE_BYTES)
int unitseam_max_sample_value_bytes = HISTOGRAM_MAX_SAMPLE_VALUE_BYTES;

/* extract one value into a fresh 8-slot reservoir: returns extract ()'s result, *kept = values in the reservoir */
bool
unitseam_extract_str (const DB_VALUE *v, std::int64_t *too_wide, std::size_t *kept, std::uint64_t *seen)
{
  cubsampling::reservoir_sampler<std::string> rs (8, cubsampling::RESERVOIR_DEFAULT_SEED);
  cubsampling::hyperloglog hll;
  bool r = extract<std::string> (v, rs, &hll, too_wide);
  *kept = rs.samples ().size ();
  *seen = rs.seen ();
  return r;
}

char *
unitseam_build_blob_str (std::vector<std::string> &samples, int max_buckets, std::int64_t n_total, std::int64_t n_nn,
			 double wide_frac, int *blob_length, INT64 *out_ndv, INT64 ndv_hint)
{
  return build_blob<std::string> (NULL, samples, DB_TYPE_VARCHAR, 0, max_buckets, n_total, n_nn, wide_frac,
				  blob_length, out_ndv, ndv_hint);
}

INT64
unitseam_ndv_grouped (std::int64_t total_sample, std::int64_t d_total, std::int64_t f1_total, std::int64_t n_nn,
		      double wide_frac)
{
  return estimate_ndv_from_grouped (total_sample, d_total, f1_total, n_nn, wide_frac);
}

/* the serial and the parallel path over the same values: one collector fed every value, or `workers` collectors fed
 * round-robin and merged into a fresh one the way parallel_scan_merge_multi () does. Returns too_wide_fraction (). */
double
unitseam_wide_fraction (const std::vector<DB_VALUE *> &vals, int workers, std::int64_t *too_wide_rows,
			std::int64_t *null_rows)
{
  typedef col_collector_t<std::string> C;
  if (workers <= 1)
    {
      C c (1, DB_TYPE_VARCHAR, value_category::string, 1000, 0);
      for (DB_VALUE *v : vals)
	{
	  c.feed (v);
	}
      *too_wide_rows = c.too_wide_rows;
      *null_rows = c.null_rows;
      return c.too_wide_fraction ();
    }
  std::vector<C *> ws;
  for (int w = 0; w < workers; w++)
    {
      ws.push_back (new C (1, DB_TYPE_VARCHAR, value_category::string, 1000, 0));
    }
  for (std::size_t i = 0; i < vals.size (); i++)
    {
      ws[i % workers]->feed (vals[i]);
    }
  C fin (1, DB_TYPE_VARCHAR, value_category::string, 1000, 0);
  std::vector<col_collector *> peers (ws.begin (), ws.end ());
  std::int64_t nulls = 0;
  for (C *w : ws)
    {
      nulls += w->null_rows;
    }
  fin.null_rows = nulls;
  fin.merge_peers (peers, 1000);
  for (C *w : ws)
    {
      delete w;
    }
  *too_wide_rows = fin.too_wide_rows;
  *null_rows = fin.null_rows;
  return fin.too_wide_fraction ();
}
#else
int unitseam_max_sample_value_bytes = -1;
bool
unitseam_extract_str (const DB_VALUE *v, std::int64_t *too_wide, std::size_t *kept, std::uint64_t *seen)
{
  cubsampling::reservoir_sampler<std::string> rs (8, cubsampling::RESERVOIR_DEFAULT_SEED);
  cubsampling::hyperloglog hll;
  *too_wide = -1;
  bool r = extract<std::string> (v, rs, &hll);
  *kept = rs.samples ().size ();
  *seen = rs.seen ();
  return r;
}
char *
unitseam_build_blob_str (std::vector<std::string> &, int, std::int64_t, std::int64_t, double, int *, INT64 *, INT64)
{
  return NULL;
}
INT64
unitseam_ndv_grouped (std::int64_t, std::int64_t, std::int64_t, std::int64_t, double)
{
  return -1;
}
double
unitseam_wide_fraction (const std::vector<DB_VALUE *> &, int, std::int64_t *too_wide_rows, std::int64_t *)
{
  *too_wide_rows = -1;
  return -1.0;
}
#endif
