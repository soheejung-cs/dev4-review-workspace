/* appended to src/optimizer/query_planner.c (CS_MODE) for PR#9304 (CBRD-29096): reach the TU-static predicate that
 * keeps a join's LIMIT-drive plan apart (qo_plan_drives_limit_only ()), new in the head. qo_scan_has_data_filter () of
 * the first head 7d6e1081e left in 00417949b: a heap filter is priced by its selectivity. */
bool
unitseam_plan_drives_limit_only (QO_PLAN * plan)
{
  return qo_plan_drives_limit_only (plan);
}
