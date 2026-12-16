/* appended to histogram_cl.cpp: reach the TU-static probe-key extractor histogram_extract_key () (PR#9294,
 * CBRD-29079). Unpacks hist::histogram_key into plain fields so the test does not depend on the struct layout.
 * kind: 0 invalid, 1 i64, 2 dbl, 3 str, 4 u64, -1 another enumerator (the enum class is compared, not cast). */
bool
unitseam_extract_key (const DB_VALUE *v, int column_type, int *kind, double *dbl, long long *i64)
{
  hist::histogram_key key;
  const bool ok = histogram_extract_key (v, (DB_TYPE) column_type, key);

  if (key.kind == hist::histogram_key_kind::invalid)
    {
      *kind = 0;
    }
  else if (key.kind == hist::histogram_key_kind::i64)
    {
      *kind = 1;
    }
  else if (key.kind == hist::histogram_key_kind::dbl)
    {
      *kind = 2;
    }
  else if (key.kind == hist::histogram_key_kind::str)
    {
      *kind = 3;
    }
  else if (key.kind == hist::histogram_key_kind::u64)
    {
      *kind = 4;
    }
  else
    {
      *kind = -1;
    }
  *dbl = key.dbl;
  *i64 = (long long) key.i64;
  return ok;
}
