/*
 * PR#9699 (CBRD-29640) -- pt_coerce_expression_argument () of src/parser/type_checking.c (CS_MODE).
 * Contract: def_type PT_TYPE_NULL (the other operand is a NULL) is no type. The argument stays the node it was, with no
 * CAST around it, and neither the node nor its position in host_var_expected_domains takes the NULL domain.
 * Any other def_type types the bind and its position as before.
 * base (2ca7983be) records the NULL domain (N1, N2 FAIL) and wraps the expression in CAST (... AS NULL) (N3 FAILS).
 */
#include "catch.hpp"
#include "config.h"
#include "dbtype.h"
#include "parser.h"
#include "parse_tree.h"
#include "object_primitive.h"
#include "object_domain.h"
#include "system_parameter.h"
#include "error_manager.h"
#include "error_code.h"
#include "language_support.h"
#include "intl_support.h"
#include "environment_variable.h"
#include "string_regex.hpp"
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

/* the appendix (hooks.cpp) */
int ut_coerce_arg (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE ** arg, PT_TYPE_ENUM def_type);

/* schema_manager.c sm_remove_qualifier_name () (C++ linkage): the printing at the end of pt_fold_const_expr () strips the
 * owner from a resolved name -- the part after the first '.', or the name as it is (PR#8803 D1 aborted on the auto stub) */
/* keyword.c pt_is_keyword () (C linkage, parser.h): the printing quotes a name that is a keyword -- the names of these
 * cases (c, t, next_term) are none */
extern "C" bool
pt_is_keyword (const char *s)
{
  return false;
}

const char *
sm_remove_qualifier_name (const char *name)
{
  const char *dot = (name != NULL) ? strchr (name, '.') : NULL;
  return (dot != NULL) ? dot + 1 : name;
}

/* ---------------------------------------------------------------- fakes */

/* system_parameter.c static initializers (the regex engine keyword table) */
namespace cubregex
{
  const char *get_engine_name (const engine_type & type)
  {
    return type == engine_type::LIB_RE2 ? "re2" : "cppstd";
  }
}

/* environment_variable.c: no CUBRID_* variable is set */
const char *
envvar_get (const char *)
{
  return NULL;
}

/* environment_variable.c envvar_trim_char body */
void
envvar_trim_char (char *env_val, const int c)
{
  if (env_val == NULL)
    {
      return;
    }
  size_t size = strlen (env_val);
  if (*env_val == c && size > 2)
    {
      memmove (env_val, env_val + 1, size - 2);
      env_val[size - 2] = '\0';
    }
}

/* string_opfunc.c: calendar names of a built-in locale; nothing here reads them */
void
init_builtin_calendar_names (LANG_LOCALE_DATA * lld)
{
}

/* db_date.c: the local AM/PM strings of date parsing; not read here */
void
db_date_locale_init (void)
{
}

/* scanner_support.c pt_parser_line_col (): no lexer, position 0 */
extern "C" void
pt_parser_line_col (PT_NODE * node)
{
  if (node == NULL)
    {
      return;
    }
  node->line_number = 0;
  node->column_number = 0;
}

/* name_resolution.c: a parser that resolved no dblink table has no column lists to free */
void
pt_free_dblink_remote_cols (PARSER_CONTEXT * parser)
{
}

/* xasl_generation.c:4261 pt_is_single_tuple () verbatim: a SELECT with GROUP BY is not single-row, else it is when it
 * is an aggregate one (the real pt_has_aggregate () of parser_support.c) */
int
pt_is_single_tuple (PARSER_CONTEXT * parser, PT_NODE * select_node)
{
  if (select_node->info.query.q.select.group_by != NULL)
    {
      return false;
    }

  return pt_has_aggregate (parser, select_node);
}

/* error_context.cpp: one level is enough here (nothing pushes) */
namespace
{
  int g_er = NO_ERROR;
}

void
er_set (int, const char *, const int, int err_id, int, ...)
{
  g_er = err_id;
}

int
er_errid (void)
{
  return g_er;
}

void
er_clear (void)
{
  g_er = NO_ERROR;
}

/* ---------------------------------------------------------------- builders */
namespace
{
  struct bind_tree
  {
    PARSER_CONTEXT *parser;
    TP_DOMAIN *expected[1];

    bind_tree ()
    {
      lang_init_builtin ();
      (void) lang_set_charset_lang ("en_US.utf8");
      g_er = NO_ERROR;
      parser = parser_create_parser ();
      expected[0] = NULL;
      parser->host_var_count = 1;
      parser->host_var_expected_domains = expected;
    }
    ~bind_tree ()
    {
      parser->host_var_count = 0;
      parser->host_var_expected_domains = NULL;
      parser_free_parser (parser);
    }

    PT_NODE *bind (TP_DOMAIN * d)
    {
      PT_NODE *hv = parser_new_node (parser, PT_HOST_VAR);
      hv->info.host_var.index = 0;
      hv->info.host_var.var_type = PT_HOST_IN;
      hv->type_enum = PT_TYPE_MAYBE;
      hv->expected_domain = d;
      expected[0] = d;
      return hv;
    }

    PT_NODE *expr (PT_OP_TYPE op, PT_NODE * a, PT_NODE * b)
    {
      PT_NODE *e = parser_new_node (parser, PT_EXPR);
      e->info.expr.op = op;
      e->info.expr.arg1 = a;
      e->info.expr.arg2 = b;
      e->type_enum = PT_TYPE_MAYBE;
      return e;
    }

    PT_NODE *null_value ()
    {
      PT_NODE *v = parser_new_node (parser, PT_VALUE);
      v->type_enum = PT_TYPE_NULL;
      return v;
    }
  };
}

TEST_CASE ("PR9699 N1: a bind compared with NULL keeps the domain its position has", "[contract]")
{
  bind_tree t;
  TP_DOMAIN *varchar = tp_domain_resolve_default (DB_TYPE_VARCHAR);
  PT_NODE *hv = t.bind (varchar);
  PT_NODE *eq = t.expr (PT_EQ, t.null_value (), hv);
  PT_NODE *arg = hv;

  REQUIRE (ut_coerce_arg (t.parser, eq, &arg, PT_TYPE_NULL) == NO_ERROR);
  CHECK (arg == hv);
  CHECK (hv->expected_domain == varchar);
  CHECK (t.expected[0] == varchar);
}

TEST_CASE ("PR9699 N2 (boundary): a bind that no context typed yet stays untyped", "[contract]")
{
  bind_tree t;
  PT_NODE *hv = t.bind (NULL);
  PT_NODE *eq = t.expr (PT_EQ, t.null_value (), hv);
  PT_NODE *arg = hv;

  REQUIRE (ut_coerce_arg (t.parser, eq, &arg, PT_TYPE_NULL) == NO_ERROR);
  CHECK (arg == hv);
  CHECK (hv->expected_domain == NULL);
  CHECK (t.expected[0] == NULL);
}

TEST_CASE ("PR9699 N3: an expression over a bind compared with NULL gets no CAST", "[contract]")
{
  bind_tree t;
  PT_NODE *plus = t.expr (PT_PLUS, t.bind (NULL), t.null_value ());
  PT_NODE *eq = t.expr (PT_EQ, t.null_value (), plus);
  PT_NODE *arg = plus;

  REQUIRE (ut_coerce_arg (t.parser, eq, &arg, PT_TYPE_NULL) == NO_ERROR);
  CHECK (arg == plus);
  CHECK (arg->info.expr.op == PT_PLUS);
}

TEST_CASE ("PR9699 N4 (control): a mate with a type still types the bind and its position", "[contract]")
{
  bind_tree t;
  PT_NODE *hv = t.bind (NULL);
  PT_NODE *eq = t.expr (PT_EQ, t.null_value (), hv);
  PT_NODE *arg = hv;

  REQUIRE (ut_coerce_arg (t.parser, eq, &arg, PT_TYPE_INTEGER) == NO_ERROR);
  REQUIRE (hv->expected_domain != NULL);
  CHECK (TP_DOMAIN_TYPE (hv->expected_domain) == DB_TYPE_INTEGER);
  CHECK (t.expected[0] == hv->expected_domain);
}
