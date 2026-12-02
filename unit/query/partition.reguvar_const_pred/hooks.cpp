/* unitseam appendix to src/query/partition.c (same TU): calls the static partition_is_reguvar_const (), which
 * partition_get_value_from_inarith () asks before it computes the value side of a term for pruning. */
bool
unitseam_partition_is_reguvar_const (const PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * regu)
{
  return partition_is_reguvar_const (pinfo, regu);
}
