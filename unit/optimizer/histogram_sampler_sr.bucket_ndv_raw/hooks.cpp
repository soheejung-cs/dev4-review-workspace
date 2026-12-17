/* appended to src/optimizer/histogram/histogram_sampler_sr.cpp (SERVER_MODE): build_blob () is a template in an
 * anonymous namespace; this calls it for a BIGINT sample. */
char *
unitseam_build_blob_i64 (std::vector<std::int64_t> &samples, int max_buckets, std::int64_t n_total, std::int64_t n_nn,
			 int *blob_length, INT64 *out_ndv, INT64 ndv_hint)
{
#if defined (HISTOGRAM_MAX_SAMPLE_VALUE_BYTES)
  /* CBRD-29137 (PR#9323) added the fraction of the values left out of the sample for their size: none here */
  return build_blob<std::int64_t> (NULL, samples, DB_TYPE_BIGINT, 0, max_buckets, n_total, n_nn, 0.0, blob_length,
				   out_ndv, ndv_hint);
#else
  return build_blob<std::int64_t> (NULL, samples, DB_TYPE_BIGINT, 0, max_buckets, n_total, n_nn, blob_length, out_ndv,
				   ndv_hint);
#endif
}
