/* appended to src/optimizer/query_graph.c (CS_MODE): reach the TU-static qo_get_attr_info () and
 * qo_free_attr_info () of PR#9193 (CBRD-28746) B-5. Both exist on every revision; what they leave differs
 * (see test.cpp). */
QO_ATTR_INFO *
unitseam_get_attr_info (QO_ENV * env, QO_SEGMENT * seg)
{
  return qo_get_attr_info (env, seg);
}

void
unitseam_free_attr_info (QO_ENV * env, QO_ATTR_INFO * info)
{
  qo_free_attr_info (env, info);
}
