/*
 * CBRD-29652 (PR#9705) -- qo_index_has_bit_attr (): does the key of an index have a BIT or BIT VARYING column?
 * attributes[] of a function index holds the key columns without the function (attr_index_start of them), then the
 * function arguments that are not key columns, then NULL; col_num counts the function key as well.
 * Real code: the TU, object_primitive.c (the type table). Structures are zeroed and hold only the fields the predicate reads.
 */
#include "catch.hpp"
#include "config.h"
#include "parser.h"
#include "optimizer.h"
#include "query_graph.h"
#include "query_planner.h"
#include "class_object.h"
#include "object_domain.h"
#include "object_primitive.h"
#include <cstring>
#include <vector>

bool unitseam_index_has_bit_attr (QO_INDEX_ENTRY * index_entryp);

namespace
{
  /* cols: the types in attributes[]; n_key: how many of them are key columns; func: the function result, or NULL type */
  bool has_bit (std::vector<DB_TYPE> cols, int n_key, DB_TYPE func = DB_TYPE_NULL)
  {
    static SM_ATTRIBUTE attrs[8];
    static TP_DOMAIN doms[8], fdom;
    SM_ATTRIBUTE *list[9] = { NULL };
    SM_CLASS_CONSTRAINT cons;
    SM_FUNCTION_INFO fi;
    QO_INDEX_ENTRY entry;

    memset ((void *) &cons, 0, sizeof (cons));
    memset ((void *) &fi, 0, sizeof (fi));
    memset ((void *) &entry, 0, sizeof (entry));
    for (size_t i = 0; i < cols.size (); i++)
      {
	memset ((void *) &attrs[i], 0, sizeof (attrs[i]));
	memset ((void *) &doms[i], 0, sizeof (doms[i]));
	doms[i].type = pr_type_from_id (cols[i]);
	attrs[i].domain = &doms[i];
	list[i] = &attrs[i];
      }
    cons.attributes = list;
    entry.constraints = &cons;
    entry.col_num = n_key;
    if (func != DB_TYPE_NULL)
      {
	memset ((void *) &fdom, 0, sizeof (fdom));
	fdom.type = pr_type_from_id (func);
	fi.fi_domain = &fdom;
	fi.attr_index_start = n_key;
	cons.func_index_info = &fi;
	entry.col_num = n_key + 1;
      }
    return unitseam_index_has_bit_attr (&entry);
  }
}

TEST_CASE ("C1 [contract] a plain index: any BIT or BIT VARYING key column counts, the first or the last", "[contract]")
{
  CHECK_FALSE (has_bit ({ DB_TYPE_INTEGER, DB_TYPE_VARCHAR }, 2));
  CHECK (has_bit ({ DB_TYPE_BIT, DB_TYPE_INTEGER }, 2));
  CHECK (has_bit ({ DB_TYPE_INTEGER, DB_TYPE_VARBIT }, 2));
}

TEST_CASE ("C2 [contract] a function index whose arguments are all key columns: reads no entry past the key columns", "[contract]")
{
  CHECK_FALSE (has_bit ({ DB_TYPE_INTEGER, DB_TYPE_INTEGER }, 2, DB_TYPE_INTEGER));
  CHECK (has_bit ({ DB_TYPE_INTEGER, DB_TYPE_BIT }, 2, DB_TYPE_INTEGER));
}

TEST_CASE ("C3 [contract] a BIT argument that is not a key column does not count", "[contract]")
{
  CHECK_FALSE (has_bit ({ DB_TYPE_INTEGER, DB_TYPE_BIT }, 1, DB_TYPE_INTEGER));
}

TEST_CASE ("C4 [contract] a BIT or BIT VARYING function result counts", "[contract]")
{
  CHECK (has_bit ({ DB_TYPE_INTEGER, DB_TYPE_INTEGER }, 1, DB_TYPE_BIT));
  CHECK (has_bit ({ DB_TYPE_INTEGER }, 1, DB_TYPE_VARBIT));
}

TEST_CASE ("C5 [contract] an index on the function alone", "[contract]")
{
  CHECK_FALSE (has_bit ({ DB_TYPE_BIT }, 0, DB_TYPE_INTEGER));
  CHECK (has_bit ({ DB_TYPE_INTEGER }, 0, DB_TYPE_BIT));
}
