/* appended to src/optimizer/query_planner.c (CS_MODE) for PR#9304 (CBRD-29096): reach the TU-static predicates that
 * keep a join's LIMIT-drive plan apart (qo_plan_drives_limit_only ()) and keep a scan with a heap filter whole
 * (qo_scan_has_data_filter ()). Both are new in the head. */
bool
unitseam_plan_drives_limit_only (QO_PLAN * plan)
{
  return qo_plan_drives_limit_only (plan);
}

bool
unitseam_scan_has_data_filter (QO_PLAN * plan)
{
  return qo_scan_has_data_filter (plan);
}
