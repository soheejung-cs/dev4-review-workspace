/* appended to src/query/execute_schema.c: SM_PARTITION_ALTER_INFO and do_create_partition_constraint () are TU-local */
int
unit_create_partition_constraint (PT_NODE * alter, SM_CLASS * root_class, SM_CLASS_CONSTRAINT * cons, MOP root_op)
{
  SM_PARTITION_ALTER_INFO pinfo;
  memset (&pinfo, 0, sizeof (pinfo));
  pinfo.root_op = root_op;
  return do_create_partition_constraint (alter, root_class, cons, &pinfo);
}
