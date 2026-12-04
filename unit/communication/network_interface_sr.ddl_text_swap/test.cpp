/*
 * Contract suite -- CBRD-28448 (PR#8858): the two request handlers of src/communication/network_interface_sr.cpp
 * that keep the DDL statement text tranlist shows (LOG_TDES.ddl_sql_user_text).
 *   stdes_set_query_start_info ()   (NET_SERVER_TDES_SET_QUERY_START_INFO)
 *   stdes_reset_query_start_info () (NET_SERVER_TDES_RESET_QUERY_START_INFO)
 * PR#8858 TO-BE (body "Implementation", commit 1): SET copies the new text outside TR_TABLE_CS, swaps the pointer and
 * the times in TR_TABLE_CS write mode, frees the old text after the exit; RESET detaches the text in write mode and
 * frees it after the exit; SET/RESET also keep LOG_TDES.ddl_start_time (commit 2, head only).
 *
 * Real code: the two handlers. Fakes (other TUs), each playing the real function named:
 *   or_unpack_string_nocopy (object_representation.c: points *string into the request buffer): the test's request
 *       buffer holds the char * itself, the fake hands it back (NULL = a packed NULL string).
 *   csect_enter / csect_exit (critical_section.c; TR_TABLE_CS_ENTER/EXIT, log_impl.h:79-84): record the cs index,
 *       the mode (csect_enter = write) and the tdes text pointer at each enter and exit.
 *   log_get_clock_msec (log_manager.c): returns the scripted clock.
 *   css_send_data_to_client (server_support.c): counts the replies.
 * log_Gl is the auto stub; the test fills trantable.all_tdes for LOG_FIND_TDES. The thread entry and the tdes are
 * raw zeroed storage with the fields the handlers read (tran_index, conn_entry; the four tdes fields).
 * Leak check: glibc mallinfo ().uordblks around the calls (the text is strdup()ed with 4 KiB of padding).
 *
 * Tags. [contract]. Expected base (develop) FAILs, all PR TO-BE: S2 (the first text leaks), S3 and R1 (no
 * TR_TABLE_CS), S4 (a NULL text keeps the old one), D1 (no ddl_start_time).
 */
#include "catch.hpp"
#include "config.h"
#include "dbtype_def.h"
#include "error_manager.h"
#include "connection_defs.h"
#include "log_impl.h"
#include "thread_entry.hpp"
#include "network_interface_sr.h"
#include "critical_section.h"
#include <cstring>
#include <malloc.h>
#include <string>
#include <type_traits>
#include <vector>

namespace
{
  struct cs_event
  {
    bool enter;
    int cs_index;
    char *text_at;		/* tdes->ddl_sql_user_text when the event ran */
  };

  struct world
  {
    std::vector<cs_event> cs;
    INT64 clock = 0;
    int replies = 0;
  };
  world W;

  const int X = 1;
  alignas (cubthread::entry) unsigned char thr_mem[sizeof (cubthread::entry)];
  alignas (LOG_TDES) unsigned char tdes_mem[2][sizeof (LOG_TDES)];
  LOG_TDES *tdes_ptrs[2];
  LOG_ADDR_TDESAREA area_dummy;

  cubthread::entry &T () { return *reinterpret_cast < cubthread::entry * >(thr_mem); }
  LOG_TDES &TD () { return *reinterpret_cast < LOG_TDES * >(tdes_mem[X]); }

  /* ddl_start_time exists only from PR#8858 on */
  template < typename D > auto ddl_start (D * d, int)->decltype (d->ddl_start_time) { return d->ddl_start_time; }
  template < typename D > INT64 ddl_start (D *, long) { return -12345; }
  const INT64 NO_FIELD = -12345;

  void
  reset ()
  {
    W = world ();
    W.cs.reserve (64);	/* the fake csect_enter () must not allocate inside a leak window */
    std::memset (thr_mem, 0, sizeof (thr_mem));
    std::memset (tdes_mem, 0, sizeof (tdes_mem));
    T ().tran_index = X;
    T ().conn_entry = NULL;
    for (int i = 0; i < 2; i++)
      {
	tdes_ptrs[i] = reinterpret_cast < LOG_TDES * >(tdes_mem[i]);
      }
    log_Gl.trantable.num_total_indices = 2;
    log_Gl.trantable.all_tdes = tdes_ptrs;
    log_Gl.trantable.area = &area_dummy;
  }

  std::string
  big_text (char c)
  {
    return std::string ("CREATE TABLE t (a INT) COMMENT '") + std::string (4096, c) + "'";
  }

  void
  set_req (const char *text)
  {
    char *req[1] = { const_cast < char *>(text) };
    stdes_set_query_start_info (&T (), 1, reinterpret_cast < char *>(req), (int) sizeof (req));
  }

  void
  reset_req ()
  {
    stdes_reset_query_start_info (&T (), 2, NULL, 0);
  }

  long
  heap_in_use ()
  {
    return (long) mallinfo ().uordblks;
  }

  int
  count (bool enter)
  {
    int n = 0;
    for (const cs_event & e:W.cs)
      {
	n += (e.enter == enter && e.cs_index == CSECT_TRAN_TABLE) ? 1 : 0;
      }
    return n;
  }
}

/* ======================================================================================================== fakes */

char *
or_unpack_string_nocopy (char *ptr, char **string)
{
  *string = *reinterpret_cast < char **>(ptr);
  return ptr + sizeof (char *);
}

int
csect_enter (THREAD_ENTRY * thread_p, int cs_index, int wait_secs)
{
  W.cs.push_back ({true, cs_index, TD ().ddl_sql_user_text});
  return NO_ERROR;
}

int
csect_exit (THREAD_ENTRY * thread_p, int cs_index)
{
  W.cs.push_back ({false, cs_index, TD ().ddl_sql_user_text});
  return NO_ERROR;
}

INT64
log_get_clock_msec (void)
{
  return W.clock;
}

unsigned int
css_send_data_to_client (CSS_CONN_ENTRY * conn, unsigned int eid, char *buffer, int buffer_size, int wait_time)
{
  W.replies++;
  return 0;
}

/* ======================================================================================================== cases */

TEST_CASE ("S1 SET on a fresh transaction: a copy of the text, query and transaction start at the clock, one reply",
	   "[contract]")
{
  reset ();
  W.clock = 1000;
  std::string a = big_text ('a');
  set_req (a.c_str ());

  REQUIRE (TD ().ddl_sql_user_text != NULL);
  CHECK (TD ().ddl_sql_user_text != a.c_str ());
  CHECK (std::string (TD ().ddl_sql_user_text) == a);
  CHECK (TD ().query_start_time == 1000);
  CHECK (TD ().tran_start_time == 1000);
  CHECK (W.replies == 1);
  reset_req ();
}

TEST_CASE ("S2 SET again in the same transaction frees the earlier text: SET, SET, RESET leave nothing allocated",
	   "[contract]")
{
  reset ();
  std::string a = big_text ('a');
  std::string b = big_text ('b');
  long before = heap_in_use ();

  W.clock = 1000;
  set_req (a.c_str ());
  W.clock = 2000;
  set_req (b.c_str ());
  REQUIRE (TD ().ddl_sql_user_text != NULL);
  CHECK (std::string (TD ().ddl_sql_user_text) == b);
  CHECK (TD ().query_start_time == 2000);
  CHECK (TD ().tran_start_time == 1000);	/* the transaction start stays */
  reset_req ();

  CHECK (TD ().ddl_sql_user_text == NULL);
  CHECK (heap_in_use () - before == 0);
}

TEST_CASE ("S3 SET swaps the text inside TR_TABLE_CS write mode: old text at the enter, the new one at the exit",
	   "[contract]")
{
  reset ();
  std::string a = big_text ('a');
  std::string b = big_text ('b');
  set_req (a.c_str ());
  char *first = TD ().ddl_sql_user_text;
  W.cs.clear ();

  set_req (b.c_str ());
  REQUIRE (count (true) == 1);
  REQUIRE (count (false) == 1);
  REQUIRE (W.cs.size () == 2);
  CHECK (W.cs[0].enter);
  CHECK (W.cs[0].text_at == first);
  CHECK (!W.cs[1].enter);
  CHECK (W.cs[1].text_at == TD ().ddl_sql_user_text);
  CHECK (W.cs[1].text_at != first);
  reset_req ();
}

TEST_CASE ("R1 RESET detaches the text inside TR_TABLE_CS write mode and zeroes the query start; one reply",
	   "[contract]")
{
  reset ();
  W.clock = 1000;
  std::string a = big_text ('a');
  set_req (a.c_str ());
  char *first = TD ().ddl_sql_user_text;
  W.cs.clear ();
  W.replies = 0;

  reset_req ();
  REQUIRE (count (true) == 1);
  REQUIRE (count (false) == 1);
  CHECK (W.cs[0].text_at == first);
  CHECK (W.cs[1].text_at == NULL);
  CHECK (TD ().ddl_sql_user_text == NULL);
  CHECK (TD ().query_start_time == 0);
  CHECK (TD ().tran_start_time == 1000);	/* RESET does not touch the transaction start */
  CHECK (W.replies == 1);
}

TEST_CASE ("R2 (boundary) RESET with no text: nothing to free, the query start is zeroed, CS balanced", "[contract]")
{
  reset ();
  TD ().query_start_time = 777;
  long before = heap_in_use ();
  reset_req ();
  CHECK (TD ().ddl_sql_user_text == NULL);
  CHECK (TD ().query_start_time == 0);
  CHECK (count (true) == count (false));
  CHECK (heap_in_use () - before == 0);
}

TEST_CASE ("S4 (boundary) SET with a NULL text drops the earlier text: no text is shown, nothing stays allocated",
	   "[contract]")
{
  reset ();
  std::string a = big_text ('a');
  long before = heap_in_use ();
  set_req (a.c_str ());
  W.clock = 3000;
  set_req (NULL);
  CHECK (TD ().ddl_sql_user_text == NULL);
  CHECK (TD ().query_start_time == 3000);
  CHECK (heap_in_use () - before == 0);
  reset_req ();
}

TEST_CASE ("D1 (PR TO-BE) SET records the DDL start in ddl_start_time, RESET clears it", "[contract]")
{
  reset ();
  REQUIRE (ddl_start (&TD (), 0) != NO_FIELD);
  W.clock = 5000;
  std::string a = big_text ('a');
  set_req (a.c_str ());
  CHECK (ddl_start (&TD (), 0) == 5000);
  CHECK (ddl_start (&TD (), 0) == TD ().query_start_time);
  reset_req ();
  CHECK (ddl_start (&TD (), 0) == 0);
}
