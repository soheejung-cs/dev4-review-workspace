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
(* Variants (constants):                                                   *)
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
(***************************************************************************)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS Floor,          \* the floor every operator gets (min with its ceiling)
          L,              \* the server's work memory limit (> 0)
          Q,              \* memctx_query_work_mem_size, 0 = no limit
          Batch,          \* MEMCTX_ACCOUNT_BATCH
          ResVals,        \* the reservations an operator may set
          MaxEpoch,       \* executions per thread
          MaxStarts,      \* starts per operator
          LEAK_ON_ERROR,
          CROSS_RELEASE,
          APTR_JOBS,
          APTR_RELEASE_ON_WORKER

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
          handed,   \* a job's storage left by the worker's clear to t1's qexec_clear_xasl
          acq, rel, \* ghosts: grants taken and released, per operator
          foreign   \* ghost: releases made on another thread than the grant's (the debug check of bb0cd0369)

vars == <<server, delta, exact, exec, epoch, granted, held, bytes, res, bud, handed, acq, rel, foreign>>

RECURSIVE SumSet(_, _)
SumSet(f, S) == IF S = {} THEN 0 ELSE LET x == CHOOSE y \in S : TRUE IN f[x] + SumSet(f, S \ {x})

Min(a, b) == IF a < b THEN a ELSE b
Max(a, b) == IF a > b THEN a ELSE b
FloorOf(o) == Min(Floor, CeilOf[o])

(* memctx_grant_compute (): clamp (min (ceiling x f, q - g), floor, ceiling); f = 1 up to L/2, then 2 (L - s) / L
   down to 1/16; s >= L gives the floor; q 0: no budget (integer division, as the model's units are coarse) *)
Grant(c, f, s, q, g) ==
  LET base == IF s <= L \div 2 THEN c
              ELSE IF s >= L THEN f
              ELSE Max((c * 2 * (L - s)) \div L, c \div 16)
      withq == IF q = 0 THEN base ELSE Min(base, IF g < q THEN q - g ELSE 0)
  IN Min(Max(withq, f), c)

(* memctx_reserve (): exact sum and delta of thread t move by d; the delta goes to the counter past the batch *)
ReserveOn(t, d) ==
  LET nd == delta[t] + d IN
  /\ exact' = [exact EXCEPT ![t] = @ + d]
  /\ IF nd >= Batch \/ nd <= -Batch
       THEN /\ server' = server + nd
            /\ delta' = [delta EXCEPT ![t] = 0]
       ELSE /\ server' = server
            /\ delta' = [delta EXCEPT ![t] = nd]

(* memctx_grant_release () of o on thread t: the reservation back on t, the grant out of its budget when that budget
   is alive on t (memctx_grant_live_budget: thread and serial), the grant zeroed *)
ReleaseOn(t, o) ==
  LET live == bud[o] # NoBud /\ bud[o][1] = t /\ exec[t] = "run" /\ epoch[t] = bud[o][2] IN
  /\ ReserveOn(t, -res[o])
  /\ granted' = IF live THEN [granted EXCEPT ![t] = Max(@ - bytes[o], 0)] ELSE granted
  /\ held' = [held EXCEPT ![o] = FALSE]
  /\ bytes' = [bytes EXCEPT ![o] = 0]
  /\ res' = [res EXCEPT ![o] = 0]
  /\ bud' = [bud EXCEPT ![o] = NoBud]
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
  /\ UNCHANGED <<server, delta, exact, held, bytes, res, bud, handed, acq, rel, foreign>>

(* an operator starts: memctx_grant_acquire.  A worker's operator (w2) runs outside an execution: no budget *)
Start(t, o) ==
  /\ Owner[o] = t
  /\ ~held[o]
  /\ acq[o] < MaxStarts
  /\ IF o \in WorkerOps THEN exec[t] = "idle" ELSE exec[t] = "run"
  /\ o \in JobOps => (APTR_JOBS /\ exec["t1"] = "run" /\ ~handed[o])
  /\ LET inexec == exec[t] = "run"
         g == Grant(CeilOf[o], FloorOf(o), Max(server, 0), IF inexec THEN Q ELSE 0, IF inexec THEN granted[t] ELSE 0)
     IN /\ held' = [held EXCEPT ![o] = TRUE]
        /\ bytes' = [bytes EXCEPT ![o] = g]
        /\ bud' = [bud EXCEPT ![o] = IF inexec THEN <<t, epoch[t]>> ELSE NoBud]
        /\ granted' = IF inexec THEN [granted EXCEPT ![t] = @ + g] ELSE granted
        /\ acq' = [acq EXCEPT ![o] = @ + 1]
  /\ UNCHANGED <<server, delta, exact, exec, epoch, res, handed, rel, foreign>>

(* the operator's memory moves: memctx_grant_reserve (hash_size, the build's estimate or table, a cache's size) *)
Grow(t, o, n) ==
  /\ Owner[o] = t
  /\ held[o]
  /\ ~handed[o]
  /\ n # res[o]
  /\ ReserveOn(t, n - res[o])
  /\ res' = [res EXCEPT ![o] = n]
  /\ UNCHANGED <<exec, epoch, granted, held, bytes, bud, handed, acq, rel, foreign>>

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
       ELSE UNCHANGED <<server, delta, exact, exec, epoch, granted, held, bytes, res, bud, acq, rel, foreign>>

(* t1's qexec_clear_xasl () clears the handed storage: clear_memoize_storage () releases what the storage still holds *)
MainClear(o) ==
  /\ o \in JobOps
  /\ handed[o]
  /\ exec["t1"] = "run"
  /\ handed' = [handed EXCEPT ![o] = FALSE]
  /\ IF held[o]
       THEN ReleaseOn("t1", o)
       ELSE UNCHANGED <<server, delta, exact, exec, epoch, granted, held, bytes, res, bud, acq, rel, foreign>>

(* the execution ends: qexec_clear_xasl () cleared every operator of it before the scope exit (an operator still
   held cannot be at this point), memctx_budget_end, then the trim of the outermost execution *)
End(t) ==
  /\ exec[t] = "run"
  /\ \A o \in OpsOf(t) \ WorkerOps : ~held[o]
  /\ t = "t1" => \A o \in JobOps : ~handed[o] /\ ~(held[o] /\ ~handed[o])	\* its jobs ended and were cleared
  /\ exec' = [exec EXCEPT ![t] = "idle"]
  /\ server' = server + delta[t]
  /\ delta' = [delta EXCEPT ![t] = 0]
  /\ UNCHANGED <<exact, epoch, granted, held, bytes, res, bud, handed, acq, rel, foreign>>

(* a trim outside an execution (a merge worker's round end) *)
Trim(t) ==
  /\ exec[t] = "idle"
  /\ delta[t] # 0
  /\ server' = server + delta[t]
  /\ delta' = [delta EXCEPT ![t] = 0]
  /\ UNCHANGED <<exact, exec, epoch, granted, held, bytes, res, bud, handed, acq, rel, foreign>>

Next ==
  \/ \E t \in Threads : Begin(t) \/ End(t) \/ Trim(t)
  \/ \E t \in Threads, o \in Ops : Start(t, o) \/ CrossClear(t, o)
  \/ \E t \in Threads, o \in Ops, n \in ResVals \cup {0} : Grow(t, o, n)
  \/ \E t \in Threads, o \in Ops, k \in Exits : Exit(t, o, k)
  \/ \E o \in JobOps : JobClear(o) \/ MainClear(o)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
HeldRes == [o \in Ops |-> IF held[o] THEN res[o] ELSE 0]

TypeOK ==
  /\ server \in Int
  /\ \A t \in Threads : exec[t] \in {"idle", "run"}
  /\ \A o \in Ops : held[o] \in BOOLEAN /\ bytes[o] \in 0..CeilOf[o] /\ res[o] \in ResVals \cup {0}

(* I1 (contract I1): the counter plus every thread's delta is the reservations of the grants alive -- at every step *)
I1_Sum == server + SumSet(delta, Threads) = SumSet(HeldRes, Ops)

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
QueryCap == Q > 0 => \A t \in Threads : granted[t] <= Q + Floor * Cardinality(OpsOf(t))

(* the relaxation: a delta never reaches the batch without going to the counter *)
DeltaBound == \A t \in Threads : delta[t] < Batch /\ delta[t] > -Batch

(* at rest (no operator, no delta left) the counter holds no reservation: no drift *)
NoDriftAtRest == ((\A o \in Ops : ~held[o]) /\ (\A t \in Threads : delta[t] = 0)) => server = 0
=============================================================================
