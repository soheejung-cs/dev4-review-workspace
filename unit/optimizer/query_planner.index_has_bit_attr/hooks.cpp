/* appended to src/optimizer/query_planner.c (CS_MODE) for PR#9705 (CBRD-29652): reach the TU-static predicate */
bool
unitseam_index_has_bit_attr (QO_INDEX_ENTRY * index_entryp)
{
  return qo_index_has_bit_attr (index_entryp);
}
