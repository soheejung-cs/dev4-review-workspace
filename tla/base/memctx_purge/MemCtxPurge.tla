------------------------------ MODULE MemCtxPurge ------------------------------
(* CBRD-28848, PR#9229 redesign: what the purge task gives back to the system (src/base/memory_context.c,
   memctx_pool_purge_period (), memctx_pool_resident_sub (), memctx_pool_purge ()).

   The pool counts its free memory whose pages are still the server's (res: blocks of one page and of two here) and,
   beside it, the least that count was since the period began (low).  At the end of a period the task gives back
   that least and no more, a block at a time, the lock released in between -- threads take and put blocks meanwhile.

   Checked: what a period's end sets out to give back is no more than the least amount that was free through the
   whole period (a ghost follows it independently of the code's word), and what is then given back is no more than
   that.  So memory some request took during the period -- which would only be faulted in again -- stays. *)
EXTENDS Naturals

CONSTANTS N1, N2,       \* blocks of one page and of two pages in all
          TRACK,        \* TRUE: the least is noted where a block leaves the pool (the code).  FALSE: only where
                        \*       the task itself takes one -- a request's taking is missed
          RESET_FIRST,  \* TRUE: the next period's least starts from the count read with the surplus, in the same
                        \*       critical section (the code).  FALSE: it is set after the purge -- what the threads
                        \*       took while the task was giving back is forgotten
          EXACT         \* TRUE: a block with more pages than are left to give stays (the code).  FALSE: the last
                        \*       block goes whole

VARIABLES free1, free2,   \* free blocks whose pages are the server's
          gone1, gone2,   \* free blocks whose pages went back
          low,            \* the code's word: the least res was since the period began
          gmin,           \* ghost: the least res truly was since the period began
          purging,        \* the task is between its period's end and the end of its purge
          surplus,        \* what this purge set out to give back
          left,           \* ... and what of it is still to give
          given,          \* what this purge gave back
          bad             \* "none", or which promise broke

vars == <<free1, free2, gone1, gone2, low, gmin, purging, surplus, left, given, bad>>

Res(f1, f2) == f1 + 2 * f2
Min(a, b) == IF a < b THEN a ELSE b
Held1 == N1 - free1 - gone1
Held2 == N2 - free2 - gone2

\* a request takes a block: one whose pages are the server's first (memctx_pool_get ()); the count goes down, and
\* with it the least (memctx_pool_resident_sub ())
Take1 == /\ free1 + gone1 > 0
         /\ IF free1 > 0
              THEN /\ free1' = free1 - 1 /\ UNCHANGED gone1
                   /\ low' = IF TRACK THEN Min(low, Res(free1 - 1, free2)) ELSE low
                   /\ gmin' = Min(gmin, Res(free1 - 1, free2))
              ELSE /\ gone1' = gone1 - 1 /\ UNCHANGED <<free1, low, gmin>>
         /\ UNCHANGED <<free2, gone2, purging, surplus, left, given, bad>>
Take2 == /\ free2 + gone2 > 0
         /\ IF free2 > 0
              THEN /\ free2' = free2 - 1 /\ UNCHANGED gone2
                   /\ low' = IF TRACK THEN Min(low, Res(free1, free2 - 1)) ELSE low
                   /\ gmin' = Min(gmin, Res(free1, free2 - 1))
              ELSE /\ gone2' = gone2 - 1 /\ UNCHANGED <<free2, low, gmin>>
         /\ UNCHANGED <<free1, gone1, purging, surplus, left, given, bad>>

\* a block comes back with its pages (memctx_pool_put ()): the count goes up, the least does not move
Put1 == Held1 > 0 /\ free1' = free1 + 1
        /\ UNCHANGED <<free2, gone1, gone2, low, gmin, purging, surplus, left, given, bad>>
Put2 == Held2 > 0 /\ free2' = free2 + 1
        /\ UNCHANGED <<free1, gone1, gone2, low, gmin, purging, surplus, left, given, bad>>

\* memctx_pool_purge_period (): the surplus is the least of the period that ends; the next period begins.  What it
\* sets out to give back must be memory that was free all through the period.
PeriodEnd ==
  /\ ~purging
  /\ purging' = TRUE /\ surplus' = low /\ left' = low /\ given' = 0
  /\ low' = IF RESET_FIRST THEN Res(free1, free2) ELSE low
  /\ gmin' = Res(free1, free2)
  /\ bad' = IF low > gmin THEN "surplus above what stayed free" ELSE bad
  /\ UNCHANGED <<free1, free2, gone1, gone2>>

\* memctx_pool_purge (): a block's pages go back, the lock released before and after; the count goes down like any
\* taking does, and the least of the period that began with it
Give1 == /\ purging /\ free1 > 0 /\ left > 0
         /\ free1' = free1 - 1 /\ gone1' = gone1 + 1
         /\ left' = left - 1 /\ given' = given + 1
         /\ low' = Min(low, Res(free1 - 1, free2)) /\ gmin' = Min(gmin, Res(free1 - 1, free2))
         /\ UNCHANGED <<free2, gone2, purging, surplus, bad>>
Give2 == /\ purging /\ free2 > 0 /\ left > 0 /\ (~EXACT \/ left >= 2)
         /\ free2' = free2 - 1 /\ gone2' = gone2 + 1
         /\ left' = (IF left >= 2 THEN left - 2 ELSE 0)
         /\ given' = given + 2
         /\ low' = Min(low, Res(free1, free2 - 1)) /\ gmin' = Min(gmin, Res(free1, free2 - 1))
         /\ bad' = IF given + 2 > surplus THEN "gave back more than the surplus" ELSE bad
         /\ UNCHANGED <<free1, gone1, purging, surplus>>
\* the purge ends, whether everything was given or not (a batch found nothing more that fits)
PurgeEnd == /\ purging
            /\ purging' = FALSE
            /\ low' = IF RESET_FIRST THEN low ELSE Res(free1, free2)
            /\ UNCHANGED <<free1, free2, gone1, gone2, gmin, surplus, left, given, bad>>

Init == /\ free1 = 0 /\ free2 = 0 /\ gone1 = N1 /\ gone2 = N2
        /\ low = 0 /\ gmin = 0 /\ purging = FALSE /\ surplus = 0 /\ left = 0 /\ given = 0 /\ bad = "none"

Next == Take1 \/ Take2 \/ Put1 \/ Put2 \/ PeriodEnd \/ Give1 \/ Give2 \/ PurgeEnd

Spec == Init /\ [][Next]_vars

TypeOK == /\ free1 \in 0 .. N1 /\ gone1 \in 0 .. N1 /\ free1 + gone1 <= N1
          /\ free2 \in 0 .. N2 /\ gone2 \in 0 .. N2 /\ free2 + gone2 <= N2
          /\ low \in 0 .. (N1 + 2 * N2) /\ gmin \in 0 .. (N1 + 2 * N2)
\* only what stayed free for a whole period goes back, and no more of it than was set out
OnlyUnused == bad = "none"
\* the code's word is the least the count truly was (and so never above the count)
LowIsMin == low = gmin /\ low <= Res(free1, free2)
\* a purge never gives back more than it set out to
NeverMore == given <= surplus
================================================================================
