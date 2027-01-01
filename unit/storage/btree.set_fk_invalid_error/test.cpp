/*
 * PR#9704 (CBRD-29649) -- btree_set_fk_invalid_error () (src/storage/btree.c): the error for a foreign key value that
 * has no parent. The search of the parent index leaves a multi-column key with the domain of that index; the key must
 * be printed in the domain it was built with.
 *
 *   C1  a multi-column key is printed in key_type, the error names the foreign key and the text, the text is freed once
 *   C2  key_type NULL (the domain could not be read): the key keeps the domain it has
 *   C3  a single-column key is not touched (its data is not a midxkey)
 *   C4  no text (out of memory): "unknown value", nothing is freed
 */
#include "catch.hpp"
#include "config.h"
#include "dbtype.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "error_manager.h"
#include "memory_alloc.h"
#include "btree.h"

#include <cstdarg>
#include <cstring>
#include <string>

static const TP_DOMAIN *g_printed_domain;
static char g_text[] = "{1, 1.5}";
static bool g_no_text;
static int g_freed, g_error;
static std::string g_arg_fk, g_arg_value;

char *
pr_valstring (const DB_VALUE * value)
{
  g_printed_domain = DB_VALUE_TYPE (value) == DB_TYPE_MIDXKEY ? value->data.midxkey.domain : NULL;
  return g_no_text ? NULL : g_text;
}

void
er_set (int severity, const char *file_name, const int line_no, int err_id, int num_args, ...)
{
  va_list ap;

  (void) severity; (void) file_name; (void) line_no;
  g_error = err_id;
  va_start (ap, num_args);
  REQUIRE (num_args == 2);
  g_arg_fk = va_arg (ap, const char *);
  g_arg_value = va_arg (ap, const char *);
  va_end (ap);
}

#if !defined (NDEBUG)
void
db_private_free_debug (THREAD_ENTRY * thrd, void *ptr, bool rc_track, const char *caller_file, int caller_line)
{
  (void) thrd; (void) rc_track; (void) caller_file; (void) caller_line;
  CHECK (ptr == g_text);
  g_freed++;
}
#else
void
db_private_free_release (THREAD_ENTRY * thrd, void *ptr, bool rc_track)
{
  (void) thrd; (void) rc_track;
  CHECK (ptr == g_text);
  g_freed++;
}
#endif

static TP_DOMAIN g_parent, g_child;

static void
midxkey (DB_VALUE * v)
{
  memset (v, 0, sizeof (*v));
  v->domain.general_info.type = DB_TYPE_MIDXKEY;
  v->data.midxkey.domain = &g_parent;	/* as the search of the parent index leaves it */
}

static int
call (DB_VALUE * v, TP_DOMAIN * key_type, bool no_text = false)
{
  g_printed_domain = NULL;
  g_no_text = no_text;
  g_freed = 0;
  g_error = 0;
  return btree_set_fk_invalid_error (NULL, v, key_type, "fk");
}

TEST_CASE ("C1 a multi-column key is printed in key_type, the text is freed once", "[contract]")
{
  DB_VALUE v;
  midxkey (&v);
  CHECK (call (&v, &g_child) == ER_FK_INVALID);
  CHECK (g_printed_domain == &g_child);
  CHECK (v.data.midxkey.domain == &g_child);
  CHECK (g_error == ER_FK_INVALID);
  CHECK (g_arg_fk == "fk");
  CHECK (g_arg_value == g_text);
  CHECK (g_freed == 1);
}

TEST_CASE ("C2 key_type NULL: the key keeps its domain", "[contract]")
{
  DB_VALUE v;
  midxkey (&v);
  CHECK (call (&v, NULL) == ER_FK_INVALID);
  CHECK (g_printed_domain == &g_parent);
}

TEST_CASE ("C3 a single-column key is not touched", "[contract]")
{
  DB_VALUE v, before;
  db_make_int (&v, 7);
  before = v;
  CHECK (call (&v, &g_child) == ER_FK_INVALID);
  CHECK (memcmp (&v, &before, sizeof (v)) == 0);
}

TEST_CASE ("C4 no text: unknown value, nothing freed", "[contract]")
{
  DB_VALUE v;
  midxkey (&v);
  CHECK (call (&v, &g_child, true) == ER_FK_INVALID);
  CHECK (g_arg_value == "unknown value");
  CHECK (g_freed == 0);
}
