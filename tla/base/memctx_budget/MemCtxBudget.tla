---------------------------- MODULE MemCtxBudget ----------------------------
(***************************************************************************)
(* CBRD-28848 phase 2: work memory grants, reservations and budgets        *)
(* (src/base/memory_context.c memctx_grant_* / memctx_reserve /            *)
(* memctx_budget_* / memctx_account_flush, and the operators' start, grow  *)
(* and clear in query_hash_join.c, query_executor.c, scan_manager.c,       *)
(* memoize.cpp, subquery_cache.c; engine 2be5fa08f).                       *)
(*                                                                         *)
(* Two threads.  t1 runs executions (qexec_execute_query: a budget per     *)
(* execution, serial = epoch) with operators a1 and a2; t2 runs an         *)
(* execution with operator b1, or, between executions, an operator w2 as a *)
(* parallel worker does (no budget: the safety net alone).  An operator    *)
(* takes a grant when it starts (memctx_grant_acquire), sets its           *)
(* reservation as it grows (memctx_grant_reserve), and is cleared on one   *)
(* of its exits (normal end, error, interrupt) by memctx_grant_release.    *)
(* A reservation moves the thread's exact sum and its delta; the delta     *)
(* reaches the shared counter when it passes Batch, or at the trim (the    *)
(* outermost execution's end, a merge worker's round end).  A grant reads  *)
(* the shared counter only (relaxed: the deltas lag).                      *)
(*                                                                         *)
(* PR#9229 review r4924474625 (engine: the commit after 54cf293bd): a      *)
(* grant counts in the server's work memory from the moment it is taken.   *)
(* What a grant holds there (memctx_grant_charge) is                       *)
(*   max (bytes - in_context, reserved)                                    *)
(* -- its ceiling, less what its operator keeps in contexts (the blocks    *)
(* count that), or what the operator keeps outside contexts once that is   *)
(* more.  memctx_grant_acquire flushes the thread's delta, then decides    *)
(* the grant from the counter and adds it with one compare and swap (one   *)
(* step here); reserve, shrink and in_context move the thread's sum by     *)
(* what they change of the charge; release takes the charge back.          *)
(*                                                                         *)
(* Variants (constants):                                                   *)
(*   RESERVE_AT_ACQUIRE  FALSE is the PR head 09b45889b: a grant adds      *)
(*                  nothing to the counter, only what its operator         *)
(*                  reserves does -- operators that start together all     *)
(*                  take their ceilings (before_admit.cfg)                 *)
(*   LEAK_ON_ERROR  an error exit drops the operator without its release   *)
(*                  (the defect the contract forbids) -- before.cfg        *)
(*   CROSS_RELEASE  another thread clears a held operator, as             *)
(*                  xasl_merge_stats () cleared the leader's memoize       *)
(*                  storage from a worker before 2be5fa08f -- cross.cfg    *)
(*   APTR_JOBS      t2 also runs a parallel aptr job of t1's execution:    *)
(*                  operator j2 starts on t2 (no budget), and the job's    *)
(*                  clear (qexec_clear_xasl_for_parallel_aptr) hands its   *)
(*                  memoize storage over to t1's qexec_clear_xasl          *)
(*   APTR_RELEASE_ON_WORKER  the job's clear releases the grant before the *)
(*                  hand-over (bb0cd0369, release_memoize_grant); FALSE is *)
(*                  c277b9236, where t1 released it -- the CTP core        *)
(*   WORKERS_IN_Q   PR#9229 review table item 12 (G11-03): the job's       *)
(*                  worker counts in t1's budget while its task runs       *)
(*                  (memctx_budget_join: the worker's account is t1's      *)
(*                  budget).  j2 is granted from what that budget has left *)
(*                  and added to it in the same step (the compare and swap *)
(*                  of the budget's granted), and leaves it at its release *)
(*                  on the worker.  FALSE is before: j2 has no budget and  *)
(*                  takes its ceiling whatever the query's has left        *)
(*                  (before_workers_q.cfg)                                 *)
(***************************************************************************)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS Floor,          \* the floor every operator gets (min with its ceiling)
          L,              \* the server's work memory limit (> 0)
          Q,              \* memctx_query_work_mem_size, 0 = no limit
          Batch,          \* MEMCTX_ACCOUNT_BATCH
          ResVals,        \* the reservations an operator may set
          MaxEpoch,       \* executions per thread
          MaxStarts,      \* starts per operator
          ShrinkVals,     \* what an operator may shrink its grant to (memctx_grant_shrink); {} = never
          CovVals,        \* what an operator may say it keeps in contexts (memctx_grant_in_context); {} = never
          RESERVE_AT_ACQUIRE,
          LEAK_ON_ERROR,
          CROSS_RELEASE,
          APTR_JOBS,
          APTR_RELEASE_ON_WORKER,
          WORKERS_IN_Q

Threads == {"t1", "t2"}
Ops == {"a1", "a2", "b1", "w2", "j2"}
Owner == [o \in Ops |-> IF o \in {"a1", "a2"} THEN "t1" ELSE "t2"]
WorkerOps == {"w2", "j2"}
JobOps == {"j2"}		\* an operator of a parallel aptr job t2 runs for t1's execution
CeilOf == [o \in Ops |-> IF o = "a2" THEN 4 ELSE 8]
OpsOf(t) == {o \in Ops : Owner[o] = t}
NoBud == <<"none", 0>>
Exits == {"normal", "error", "interrupt"}

VARIABLES server,   \* memctx_Server_reserved
          delta,    \* memctx_thread.delta_reserved
          exact,    \* memctx_thread.reserved (the exact sum, the debug check's)
          exec,     \* "run" while a qexec_execute_query () runs on the thread
          epoch,    \* the budget's serial (memctx_budget_begin)
          granted,  \* the running budget's granted
          held, bytes, res, bud,   \* per operator: MEMCTX_GRANT held / bytes / reserved / budget <<thread, serial>>
          cov,      \* per operator: MEMCTX_GRANT in_context
          handed,   \* a job's storage left by the worker's clear to t1's qexec_clear_xasl
          acq, rel, \* ghosts: grants taken and released, per operator
          foreign   \* ghost: releases made on another thread than the grant's (the debug check of bb0cd0369)

vars == <<server, delta, exact, exec, epoch, granted, held, bytes, res, bud, cov, handed, acq, rel, foreign>>

RECURSIVE SumSet(_, _)
SumSet(f, S) == IF S = {} THEN 0 ELSE LET x == CHOOSE y \in S : TRUE IN f[x] + SumSet(f, S \ {x})

Min(a, b) == IF a < b THEN a ELSE b
Max(a, b) == IF a > b THEN a ELSE b
FloorOf(o) == Min(Floor, CeilOf[o])
CeilMax == 8

(* memctx_grant_charge (): what a grant with these fields holds in the server's work memory *)
ChargeOf(b, r, c) == IF RESERVE_AT_ACQUIRE THEN Max(Max(b - c, 0), r) ELSE r
Charge(o) == ChargeOf(bytes[o], res[o], cov[o])

(* memctx_grant_compute (): clamp (min (ceiling x f, q - g), floor, ceiling); f = 1 up to L/2, then 2 (L - s) / L
   down to 1/16; s >= L gives the floor; q 0: no budget (integer division, as the model's units are coarse) *)
Grant(c, f, s, q, g) ==
  LET base == IF s <= L \div 2 THEN c
              ELSE IF s >= L THEN f
              ELSE Max((c * 2 * (L - s)) \div L, c \div 16)
      withq == IF q = 0 THEN base ELSE Min(base, IF g < q THEN q - g ELSE 0)
  IN Min(Max(withq, f), c)

(* the thread whose execution's budget operator o counts in when it starts on t: t's own, or -- a job's operator on a
   worker that joined (memctx_budget_join ()) -- t1's, the execution the job works for *)
Joined(o) == WORKERS_IN_Q /\ o \in JobOps
BudThread(t, o) == IF Joined(o) THEN "t1" ELSE t

(* memctx_grant_live_budget (): the grant's budget is alive (thread and serial) and on the chain of the thread t that
   shrinks or releases the grant -- its own execution's, or the budget its task joined *)
LiveBud(t, o) ==
  /\ bud[o] # NoBud
  /\ exec[bud[o][1]] = "run"
  /\ epoch[bud[o][1]] = bud[o][2]
  /\ (bud[o][1] = t \/ (Joined(o) /\ t = Owner[o]))

(* memctx_reserve (): exact sum and delta of thread t move by d; the delta goes to the counter past the batch *)
ReserveOn(t, d) ==
  LET nd == delta[t] + d IN
  /\ exact' = [exact EXCEPT ![t] = @ + d]
  /\ IF nd >= Batch \/ nd <= -Batch
       THEN /\ server' = server + nd
            /\ delta' = [delta EXCEPT ![t] = 0]
       ELSE /\ server' = server
            /\ delta' = [delta EXCEPT ![t] = nd]

(* memctx_grant_release () of o on thread t: what the grant holds back on t, the grant out of its budget when that
   budget is alive on t (memctx_grant_live_budget: thread and serial), the grant zeroed *)
ReleaseOn(t, o) ==
  /\ ReserveOn(t, -Charge(o))
  /\ granted' = IF LiveBud(t, o) THEN [granted EXCEPT ![bud[o][1]] = Max(@ - bytes[o], 0)] ELSE granted
  /\ held' = [held EXCEPT ![o] = FALSE]
  /\ bytes' = [bytes EXCEPT ![o] = 0]
  /\ res' = [res EXCEPT ![o] = 0]
  /\ bud' = [bud EXCEPT ![o] = NoBud]
  /\ cov' = [cov EXCEPT ![o] = 0]
  /\ rel' = [rel EXCEPT ![o] = @ + 1]
  /\ foreign' = IF t # Owner[o] THEN foreign + 1 ELSE foreign
  /\ UNCHANGED <<exec, epoch, acq>>

Init ==
  /\ server = 0
  /\ delta = [t \in Threads |-> 0]
  /\ exact = [t \in Threads |-> 0]
  /\ exec = [t \in Threads |-> "idle"]
  /\ epoch = [t \in Threads |-> 0]
  /\ granted = [t \in Threads |-> 0]
  /\ held = [o \in Ops |-> FALSE]
  /\ bytes = [o \in Ops |-> 0]
  /\ res = [o \in Ops |-> 0]
  /\ bud = [o \in Ops |-> NoBud]
  /\ cov = [o \in Ops |-> 0]
  /\ handed = [o \in Ops |-> FALSE]
  /\ acq = [o \in Ops |-> 0]
  /\ rel = [o \in Ops |-> 0]
  /\ foreign = 0

(* qexec_execute_query () begins: memctx_budget_begin (granted 0, a new serial) *)
Begin(t) ==
  /\ exec[t] = "idle"
  /\ epoch[t] < MaxEpoch
  /\ \A o \in OpsOf(t) : ~held[o]
  /\ exec' = [exec EXCEPT ![t] = "run"]
  /\ epoch' = [epoch EXCEPT ![t] = @ + 1]
  /\ granted' = [granted EXCEPT ![t] = 0]
  /\ UNCHANGED <<server, delta, exact, held, bytes, res, bud, cov, handed, acq, rel, foreign>>

(* an operator starts: memctx_grant_acquire.  A worker's operator (w2) runs outside an execution: no budget.
   RESERVE_AT_ACQUIRE: the thread's delta goes to the counter (memctx_account_flush), the grant is decided from the
   counter and added to it in the same step (the compare and swap: a grant decided from a counter another grant moved
   is decided again), and the thread's exact sum follows *)
Start(t, o) ==
  /\ Owner[o] = t
  /\ ~held[o]
  /\ acq[o] < MaxStarts
  /\ IF o \in WorkerOps THEN exec[t] = "idle" ELSE exec[t] = "run"
  /\ o \in JobOps => (APTR_JOBS /\ exec["t1"] = "run" /\ ~handed[o])
  /\ LET bt == BudThread(t, o)
         inexec == exec[t] = "run" \/ Joined(o)
         s == IF RESERVE_AT_ACQUIRE THEN server + delta[t] ELSE server
         g == Grant(CeilOf[o], FloorOf(o), Max(s, 0), IF inexec THEN Q ELSE 0, IF inexec THEN granted[bt] ELSE 0)
     IN /\ held' = [held EXCEPT ![o] = TRUE]
        /\ bytes' = [bytes EXCEPT ![o] = g]
        /\ bud' = [bud EXCEPT ![o] = IF inexec THEN <<bt, epoch[bt]>> ELSE NoBud]
        /\ granted' = IF inexec THEN [granted EXCEPT ![bt] = @ + g] ELSE granted
        /\ acq' = [acq EXCEPT ![o] = @ + 1]
        /\ IF RESERVE_AT_ACQUIRE
             THEN /\ server' = s + g
                  /\ delta' = [delta EXCEPT ![t] = 0]
                  /\ exact' = [exact EXCEPT ![t] = @ + g]
             ELSE UNCHANGED <<server, delta, exact>>
  /\ UNCHANGED <<exec, epoch, res, cov, handed, rel, foreign>>

(* the operator's memory moves: memctx_grant_reserve (hash_size, the build's estimate or table, a cache's size) *)
Grow(t, o, n) ==
  /\ Owner[o] = t
  /\ held[o]
  /\ ~handed[o]
  /\ n # res[o]
  /\ ReserveOn(t, ChargeOf(bytes[o], n, cov[o]) - Charge(o))
  /\ res' = [res EXCEPT ![o] = n]
  /\ UNCHANGED <<exec, epoch, granted, held, bytes, bud, cov, handed, acq, rel, foreign>>

(* the operator needs less than its grant: memctx_grant_shrink (a hash list scan's table, a hash join's build that
   ended in memory) -- the rest out of its budget and out of the server's work memory *)
Shrink(t, o, b) ==
  /\ Owner[o] = t
  /\ held[o]
  /\ ~handed[o]
  /\ b < bytes[o]
  /\ b >= FloorOf(o)
  /\ granted' = IF LiveBud(t, o) THEN [granted EXCEPT ![bud[o][1]] = Max(@ - (bytes[o] - b), 0)] ELSE granted
  /\ ReserveOn(t, ChargeOf(b, res[o], cov[o]) - Charge(o))
  /\ bytes' = [bytes EXCEPT ![o] = b]
  /\ UNCHANGED <<exec, epoch, held, res, bud, cov, handed, acq, rel, foreign>>

(* the operator's memory in contexts moves: memctx_grant_in_context (the blocks count it, the grant stops counting
   that much ahead) *)
Cover(t, o, c) ==
  /\ Owner[o] = t
  /\ held[o]
  /\ ~handed[o]
  /\ c # cov[o]
  /\ ReserveOn(t, ChargeOf(bytes[o], res[o], c) - Charge(o))
  /\ cov' = [cov EXCEPT ![o] = c]
  /\ UNCHANGED <<exec, epoch, granted, held, bytes, res, bud, handed, acq, rel, foreign>>

(* an exit of the operator: its clear (hjoin_build_clear, qexec_free_agg_hash_context, scan_free_hash_list_scan,
   clear_memoize_storage, sq_cache_destroy).  A clear of an operator that holds no grant does nothing, so a second
   clear (an error path's, then the final qexec_clear_xasl's) is a stutter.  LEAK_ON_ERROR: the error exit drops the
   operator's state without the release *)
Exit(t, o, k) ==
  /\ Owner[o] = t
  /\ held[o]
  /\ o \notin JobOps
  /\ UNCHANGED handed
  /\ IF LEAK_ON_ERROR /\ k = "error"
       THEN /\ held' = [held EXCEPT ![o] = FALSE]
            /\ bytes' = [bytes EXCEPT ![o] = 0]
            /\ res' = [res EXCEPT ![o] = 0]
            /\ bud' = [bud EXCEPT ![o] = NoBud]
            /\ cov' = [cov EXCEPT ![o] = 0]
            /\ UNCHANGED <<server, delta, exact, exec, epoch, granted, acq, rel, foreign>>
       ELSE ReleaseOn(t, o)

(* CROSS_RELEASE: another thread clears a held operator (the leader's memoize storage from a worker's trace merge) *)
CrossClear(t, o) ==
  /\ CROSS_RELEASE
  /\ Owner[o] # t
  /\ held[o]
  /\ o \notin JobOps
  /\ UNCHANGED handed
  /\ ReleaseOn(t, o)

(* the job's end on its worker: qexec_clear_xasl_for_parallel_aptr () -- the storage stays for t1 (its trace counts),
   and its grant goes back here when APTR_RELEASE_ON_WORKER (release_memoize_grant ()) *)
JobClear(o) ==
  /\ o \in JobOps
  /\ ~handed[o]
  /\ held[o]
  /\ handed' = [handed EXCEPT ![o] = TRUE]
  /\ IF APTR_RELEASE_ON_WORKER /\ held[o]
       THEN ReleaseOn(Owner[o], o)
       ELSE UNCHANGED <<server, delta, exact, exec, epoch, granted, held, bytes, res, bud, cov, acq, rel, foreign>>

(* t1's qexec_clear_xasl () clears the handed storage: clear_memoize_storage () releases what the storage still holds *)
MainClear(o) ==
  /\ o \in JobOps
  /\ handed[o]
  /\ exec["t1"] = "run"
  /\ handed' = [handed EXCEPT ![o] = FALSE]
  /\ IF held[o]
       THEN ReleaseOn("t1", o)
       ELSE UNCHANGED <<server, delta, exact, exec, epoch, granted, held, bytes, res, bud, cov, acq, rel, foreign>>

(* the execution ends: qexec_clear_xasl () cleared every operator of it before the scope exit (an operator still
   held cannot be at this point), memctx_budget_end, then the trim of the outermost execution *)
End(t) ==
  /\ exec[t] = "run"
  /\ \A o \in OpsOf(t) \ WorkerOps : ~held[o]
  /\ t = "t1" => \A o \in JobOps : ~handed[o] /\ ~(held[o] /\ ~handed[o])	\* its jobs ended and were cleared
  /\ exec' = [exec EXCEPT ![t] = "idle"]
  /\ server' = server + delta[t]
  /\ delta' = [delta EXCEPT ![t] = 0]
  /\ UNCHANGED <<exact, epoch, granted, held, bytes, res, bud, cov, handed, acq, rel, foreign>>

(* a trim outside an execution (a merge worker's round end) *)
Trim(t) ==
  /\ exec[t] = "idle"
  /\ delta[t] # 0
  /\ server' = server + delta[t]
  /\ delta' = [delta EXCEPT ![t] = 0]
  /\ UNCHANGED <<exact, exec, epoch, granted, held, bytes, res, bud, cov, handed, acq, rel, foreign>>

Next ==
  \/ \E t \in Threads : Begin(t) \/ End(t) \/ Trim(t)
  \/ \E t \in Threads, o \in Ops : Start(t, o) \/ CrossClear(t, o)
  \/ \E t \in Threads, o \in Ops, n \in ResVals \cup {0} : Grow(t, o, n)
  \/ \E t \in Threads, o \in Ops, b \in ShrinkVals : Shrink(t, o, b)
  \/ \E t \in Threads, o \in Ops, c \in CovVals \cup {0} : Cover(t, o, c)
  \/ \E t \in Threads, o \in Ops, k \in Exits : Exit(t, o, k)
  \/ \E o \in JobOps : JobClear(o) \/ MainClear(o)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
HeldCharge == [o \in Ops |-> IF held[o] THEN Charge(o) ELSE 0]
HeldBytes == [o \in Ops |-> IF held[o] THEN bytes[o] ELSE 0]

TypeOK ==
  /\ server \in Int
  /\ \A t \in Threads : exec[t] \in {"idle", "run"}
  /\ \A o \in Ops : held[o] \in BOOLEAN /\ bytes[o] \in 0..CeilOf[o] /\ res[o] \in ResVals \cup {0}
                    /\ cov[o] \in CovVals \cup {0}

(* I1 (contract I1): the counter plus every thread's delta is what the grants alive hold -- at every step *)
I1_Sum == server + SumSet(delta, Threads) = SumSet(HeldCharge, Ops)

(* review r4924474625: operators that start together cannot all take their ceilings.  A grant above its floor is
   decided from a counter under L that holds every grant alive (but for what the other threads have not flushed of
   their growth past their grants: under Batch each); the grants after it are floors until some go.  So the grants
   alive sum to less than L, plus that lag, plus one ceiling, plus a floor for each of the others *)
AdmitBound ==
  LET n == Cardinality({o \in Ops : held[o]}) IN
  n > 0 => SumSet(HeldBytes, Ops) <= L + (Batch - 1) * (Cardinality(Threads) - 1) - 1 + CeilMax + Floor * (n - 1)

(* I2: every grant taken is released exactly once: never twice, and none dropped once its operator is gone (a job's
   storage handed over to t1 still counts as alive until t1's clear) *)
I2_ReleasedOnce ==
  \A o \in Ops : /\ rel[o] <= acq[o]
                 /\ held[o] => rel[o] = acq[o] - 1
                 /\ (~held[o] /\ ~handed[o]) => rel[o] = acq[o]

(* the debug check of bb0cd0369 (memctx_grant_release): no grant is released on another thread than its owner's *)
OwnerReleases == foreign = 0

(* I3 (contract I2): a grant lies in [floor, ceiling] *)
I3_GrantBounds == \A o \in Ops : held[o] => FloorOf(o) <= bytes[o] /\ bytes[o] <= CeilOf[o]

(* the budget holds exactly the grants of its execution that are alive *)
BudgetExact ==
  \A t \in Threads : exec[t] = "run" =>
    granted[t] = SumSet([o \in Ops |-> IF held[o] /\ bud[o] = <<t, epoch[t]>> THEN bytes[o] ELSE 0], Ops)

(* qexec_execute_query ()'s debug checks: no grant outlives its execution, and the thread's reservations are back *)
BudgetClean == \A t \in Threads : exec[t] = "idle" => granted[t] = 0
ExactAtRest == \A t \in Threads : (exec[t] = "idle" /\ \A o \in OpsOf(t) : ~held[o]) => exact[t] = 0

(* with a query budget: the grants alive sum to Q plus a floor per operator at most (contract I2) *)
QueryCap ==
  Q > 0 => \A t \in Threads :
    granted[t] <= Q + Floor * (Cardinality(OpsOf(t)) + IF WORKERS_IN_Q /\ t = "t1" THEN Cardinality(JobOps) ELSE 0)

(* review table item 12: the query's budget holds for everything that works for the query -- t1's operators and the
   operators its jobs' workers start -- not for the main thread's alone *)
QueryCapWithWorkers ==
  LET mine == {"a1", "a2"} \cup JobOps IN
  (Q > 0 /\ exec["t1"] = "run") => SumSet(HeldBytes, mine) <= Q + Floor * Cardinality(mine)

(* the relaxation: a delta never reaches the batch without going to the counter *)
DeltaBound == \A t \in Threads : delta[t] < Batch /\ delta[t] > -Batch

(* at rest (no operator, no delta left) the counter holds no reservation: no drift *)
NoDriftAtRest == ((\A o \in Ops : ~held[o]) /\ (\A t \in Threads : delta[t] = 0)) => server = 0
=============================================================================
