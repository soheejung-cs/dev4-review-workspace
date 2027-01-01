/*
 * CBRD-29656 -- pt_data_type_to_db_domain () and pt_node_data_type_to_db_domain () (CS_MODE): a BIT or BIT VARYING
 * domain has the code set INTL_CODESET_RAW_BITS whatever the units of the parse tree data type say (the type checker
 * leaves 0 there for an expression of no fixed length). A character domain keeps the code set of its units.
 * Real code: the TU. Fake: tp_domain_new () returns a zeroed domain, so that only the TU fills the code set.
 */
#include "catch.hpp"
#include "config.h"
#include "parser.h"
#include "parse_tree.h"
#include "object_domain.h"
#include "intl_support.h"
#include <cstring>

static TP_DOMAIN the_domain;

TP_DOMAIN *
tp_domain_new (DB_TYPE)
{
  memset ((void *) &the_domain, 0, sizeof (the_domain));
  return &the_domain;
}

namespace
{
  struct result { int codeset; int precision; };

  result convert (bool meta, PT_TYPE_ENUM type, int units, int precision)
  {
    static PARSER_CONTEXT parser;
    PT_NODE dt;
    memset ((void *) &dt, 0, sizeof (dt));
    dt.node_type = PT_DATA_TYPE;
    dt.type_enum = type;
    dt.info.data_type.units = units;
    dt.info.data_type.precision = precision;
    DB_DOMAIN *d = meta ? pt_data_type_to_db_domain (&parser, &dt, NULL) : pt_node_data_type_to_db_domain (&parser, &dt, type);
    REQUIRE (d != NULL);
    return { d->codeset, d->precision };
  }
}

TEST_CASE ("C1 [contract] BIT and BIT VARYING: raw bits for units 0, for a character code set and for raw bits", "[contract]")
{
  for (bool meta : { true, false })
    {
      for (PT_TYPE_ENUM type : { PT_TYPE_BIT, PT_TYPE_VARBIT })
	{
	  for (int units : { 0, (int) INTL_CODESET_UTF8, (int) INTL_CODESET_RAW_BITS })
	    {
	      result r = convert (meta, type, units, 8);
	      CHECK (r.codeset == INTL_CODESET_RAW_BITS);
	      CHECK (r.precision == 8);
	    }
	}
    }
}

TEST_CASE ("C2 [contract] a BIT of no fixed length keeps its floating precision", "[contract]")
{
  CHECK (convert (true, PT_TYPE_BIT, 0, -1).precision == -1);
  CHECK (convert (false, PT_TYPE_BIT, 0, -1).precision == -1);
}

TEST_CASE ("C3 [contract] control: CHAR and VARCHAR take the code set of the units", "[contract]")
{
  for (bool meta : { true, false })
    {
      CHECK (convert (meta, PT_TYPE_CHAR, INTL_CODESET_UTF8, 4).codeset == INTL_CODESET_UTF8);
      CHECK (convert (meta, PT_TYPE_VARCHAR, INTL_CODESET_KSC5601_EUC, 4).codeset == INTL_CODESET_KSC5601_EUC);
    }
}
