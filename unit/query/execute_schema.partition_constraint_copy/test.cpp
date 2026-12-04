/*
 * PR#8862 (CBRD-28451) -- do_create_partition_constraint (src/query/execute_schema.c, sa mode): copy an
 * INDEX / REVERSE INDEX of the root class to new partitions (ADD / REORGANIZE PARTITION, late PARTITION BY).
 *
 * head: names and directions are the root constraint's attributes[] / asc_desc[] as they are.
 * base: walked the B-tree key type list from the statistics (classobj_find_cons_index2_col_type_list) next
 *       to attributes[] -- for a function index attributes[] is (normal columns, then the function's argument
 *       columns) while the key list is (keys with the function key at col_id), so the direction of each column
 *       after the function key shifted, and the walk stopped at the key count (a column name dropped for a
 *       function of two or more columns).
 *
 * Real: do_create_partition_constraint (). Fakes (other TUs): au_fetch_class (gives a partition class),
 * sm_add_constraint (records names / directions / function info), db_constraint_type, sm_ch_name,
 * sm_save_function_index_info / sm_free_function_index_info (shallow copy), and the base-only
 * classobj_find_cons_index2_col_type_list (returns the key list the test builds -- what the B-tree of the
 * root index carries). do_recreate_func_index_constr is a seam (same TU) and only records the call.
 */
#include "catch.hpp"
#include "dbtype_def.h"
#include "parser.h"
#include "parse_tree.h"
#include "class_object.h"
#include "schema_manager.h"
#include "authenticate.h"
#include "object_domain.h"
#include "work_space.h"
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

int unit_create_partition_constraint (PT_NODE * alter, SM_CLASS * root_class, SM_CLASS_CONSTRAINT * cons, MOP root_op);

/* ---------------------------------------------------------------- fakes */
struct add_call
{
  std::vector<std::string> names;
  std::vector<int> dirs;
  bool has_fi;
  MOP op;
};
static std::vector<add_call> g_adds;
static int g_recreate_calls;
static SM_CLASS g_sub;
static SM_PARTITION g_sub_partition;
static TP_DOMAIN *g_key_list;	/* base only: what the stats say about the root B-tree keys */

int
au_fetch_class (MOP op, SM_CLASS ** class_ptr, AU_FETCHMODE fetchmode, DB_AUTH type)
{
  (void) op; (void) fetchmode; (void) type;
  *class_ptr = &g_sub;
  return NO_ERROR;
}

int
sm_add_constraint (MOP classop, DB_CONSTRAINT_TYPE constraint_type, const char *constraint_name,
		   const char **att_names, const int *asc_desc, const int *attrs_prefix_length,
		   int class_attributes, SM_PREDICATE_INFO * predicate_info, SM_FUNCTION_INFO * fi_info,
		   const char *comment, SM_INDEX_STATUS index_status)
{
  add_call c;
  c.op = classop;
  c.has_fi = (fi_info != NULL);
  for (int i = 0; att_names[i] != NULL; i++)
    {
      c.names.push_back (att_names[i]);
      c.dirs.push_back (asc_desc[i]);
    }
  g_adds.push_back (c);
  return NO_ERROR;
}

/* declared inside extern "C" in dbi.h -- the TU calls the unmangled name */
extern "C" DB_CONSTRAINT_TYPE
db_constraint_type (const DB_CONSTRAINT * c)
{
  return c->type == SM_CONSTRAINT_REVERSE_INDEX ? DB_CONSTRAINT_REVERSE_INDEX : DB_CONSTRAINT_INDEX;
}

const char *
sm_ch_name (const MOBJ clobj)
{
  (void) clobj;
  return "c";
}

int
sm_save_function_index_info (SM_FUNCTION_INFO ** save_info, SM_FUNCTION_INFO * func_index_info)
{
  *save_info = (SM_FUNCTION_INFO *) calloc (1, sizeof (SM_FUNCTION_INFO));
  **save_info = *func_index_info;
  (*save_info)->expr_str = NULL;
  (*save_info)->expr_stream = NULL;
  return NO_ERROR;
}

void
sm_free_function_index_info (SM_FUNCTION_INFO * func_index_info)
{
  (void) func_index_info;
}

int
do_recreate_func_index_constr (PARSER_CONTEXT * parser, SM_CONSTRAINT_INFO * constr, SM_FUNCTION_INFO * func_index_info,
			       PT_NODE * alter, const char *src_cls_name, const char *new_cls_name)
{
  g_recreate_calls++;
  return NO_ERROR;
}

/* base only (head removed it): the column key types of the root B-tree, from the statistics */
TP_DOMAIN *
classobj_find_cons_index2_col_type_list (SM_CLASS_CONSTRAINT * cons, OID * root_oid)
{
  (void) cons; (void) root_oid;
  return g_key_list;
}

/* ---------------------------------------------------------------- scene */
static SM_ATTRIBUTE g_att[8];
static SM_ATTRIBUTE *g_attp[9];
static int g_asc[8];
static TP_DOMAIN g_keys[8];
static SM_CLASS_CONSTRAINT g_cons;
static SM_FUNCTION_INFO g_fi;
static SM_CLASS g_root;
static DB_OBJECT g_root_obj, g_part_obj[2];

static void
scene (SM_CONSTRAINT_TYPE type, std::vector<const char *> names, std::vector<int> dirs, std::vector<int> key_desc,
       bool function_index, bool null_asc_desc = false)
{
  g_adds.clear ();
  g_recreate_calls = 0;
  memset (&g_sub, 0, sizeof (g_sub));
  g_sub.partition = &g_sub_partition;
  memset (&g_cons, 0, sizeof (g_cons));
  memset (g_attp, 0, sizeof (g_attp));
  for (size_t i = 0; i < names.size (); i++)
    {
      memset (&g_att[i], 0, sizeof (g_att[i]));
      g_att[i].header.name = names[i];
      g_attp[i] = &g_att[i];
      g_asc[i] = dirs[i];
    }
  g_cons.name = "i";
  g_cons.type = type;
  g_cons.attributes = g_attp;
  g_cons.asc_desc = null_asc_desc ? NULL : g_asc;
  memset (&g_fi, 0, sizeof (g_fi));
  g_cons.func_index_info = function_index ? &g_fi : NULL;
  memset (g_keys, 0, sizeof (g_keys));
  for (size_t i = 0; i < key_desc.size (); i++)
    {
      g_keys[i].is_desc = key_desc[i];
      g_keys[i].next = (i + 1 < key_desc.size ())? &g_keys[i + 1] : NULL;
    }
  g_key_list = key_desc.empty ()? NULL : &g_keys[0];
}

static PT_NODE *
add_partition_alter (int nparts)
{
  PT_NODE *alter = (PT_NODE *) calloc (1, sizeof (PT_NODE));
  alter->node_type = PT_ALTER;
  alter->info.alter.code = PT_ADD_PARTITION;
  PT_NODE *prev = NULL;
  for (int i = nparts - 1; i >= 0; i--)
    {
      PT_NODE *p = (PT_NODE *) calloc (1, sizeof (PT_NODE));
      PT_NODE *n = (PT_NODE *) calloc (1, sizeof (PT_NODE));
      n->info.name.db_object = &g_part_obj[i];
      p->info.parts.name = n;
      p->next = prev;
      prev = p;
    }
  alter->info.alter.alter_clause.partition.parts = prev;
  return alter;
}

static PT_NODE *
apply_partition_alter ()
{
  PT_NODE *alter = (PT_NODE *) calloc (1, sizeof (PT_NODE));
  alter->node_type = PT_ALTER;
  alter->info.alter.code = PT_APPLY_PARTITION;
  return alter;
}

static int
run (PT_NODE * alter)
{
  memset (&g_root, 0, sizeof (g_root));
  return unit_create_partition_constraint (alter, &g_root, &g_cons, &g_root_obj);
}

using V = std::vector<std::string>;
using I = std::vector<int>;

/* ---------------------------------------------------------------- cases */

TEST_CASE ("plain (a desc, b): partition gets the root's names and directions", "[contract]")
{
  scene (SM_CONSTRAINT_INDEX, {"a", "b"}, {1, 0}, {1, 0}, false);
  REQUIRE (run (add_partition_alter (2)) == NO_ERROR);
  REQUIRE (g_adds.size () == 2);
  for (auto &c : g_adds)
    {
      CHECK (c.names == V ({"a", "b"}));
      CHECK (c.dirs == I ({1, 0}));
      CHECK_FALSE (c.has_fi);
    }
  CHECK (g_recreate_calls == 0);
}

TEST_CASE ("reverse index (b, a): loaded asc_desc is all DESC and the partition gets it", "[contract]")
{
  /* classobj_make_class_constraints forces asc_desc[j] = 1 for REVERSE types (class_object.c 3316-3320) */
  scene (SM_CONSTRAINT_REVERSE_INDEX, {"b", "a"}, {1, 1}, {0, 0}, false);
  REQUIRE (run (add_partition_alter (1)) == NO_ERROR);
  REQUIRE (g_adds.size () == 1);
  CHECK (g_adds[0].names == V ({"b", "a"}));
  CHECK (g_adds[0].dirs == I ({1, 1}));
}

TEST_CASE ("function (abs(a) desc, b): column b keeps ASC (base shifted the function key's DESC onto b)", "[contract]")
{
  /* attributes = normal columns then the function's argument: (b, a); B-tree keys = (abs(a) DESC, b ASC) */
  scene (SM_CONSTRAINT_INDEX, {"b", "a"}, {0, 0}, {1, 0}, true);
  REQUIRE (run (add_partition_alter (1)) == NO_ERROR);
  REQUIRE (g_adds.size () == 1);
  CHECK (g_adds[0].names == V ({"b", "a"}));
  CHECK (g_adds[0].dirs == I ({0, 0}));
  CHECK (g_adds[0].has_fi);
  CHECK (g_recreate_calls == 1);
}

TEST_CASE ("function of two columns (mod(a, b) desc, id): every argument name reaches the partition", "[contract]")
{
  /* attributes (id, a, b) = 3, B-tree keys (mod(a,b) DESC, id ASC) = 2: base stopped after two names */
  scene (SM_CONSTRAINT_INDEX, {"id", "a", "b"}, {0, 0, 0}, {1, 0}, true);
  REQUIRE (run (add_partition_alter (1)) == NO_ERROR);
  REQUIRE (g_adds.size () == 1);
  CHECK (g_adds[0].names == V ({"id", "a", "b"}));
  CHECK (g_adds[0].dirs == I ({0, 0, 0}));
}

TEST_CASE ("late PARTITION BY walks every user of the root class", "[contract]")
{
  scene (SM_CONSTRAINT_INDEX, {"a", "b"}, {1, 0}, {1, 0}, false);
  DB_OBJLIST u2 = { NULL, &g_part_obj[1] };
  DB_OBJLIST u1 = { &u2, &g_part_obj[0] };
  PT_NODE *alter = apply_partition_alter ();
  memset (&g_root, 0, sizeof (g_root));
  g_root.users = &u1;
  REQUIRE (unit_create_partition_constraint (alter, &g_root, &g_cons, &g_root_obj) == NO_ERROR);
  REQUIRE (g_adds.size () == 2);
  CHECK (g_adds[0].op == &g_part_obj[0]);
  CHECK (g_adds[1].dirs == I ({1, 0}));
}

TEST_CASE ("boundary: a constraint without asc_desc copies all ASC", "[contract]")
{
  scene (SM_CONSTRAINT_INDEX, {"a", "b"}, {1, 1}, {0, 0}, false, true);
  REQUIRE (run (add_partition_alter (1)) == NO_ERROR);
  REQUIRE (g_adds.size () == 1);
  CHECK (g_adds[0].dirs == I ({0, 0}));
}
