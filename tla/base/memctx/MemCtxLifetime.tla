--------------------------- MODULE MemCtxLifetime ---------------------------
(***************************************************************************)
(* CBRD-28848 phase 1: query-lifetime memory contexts on ONE thread.       *)
(*                                                                         *)
(* Phase 1 keeps a context with the thread that created it, so the         *)
(* lifetime rules are a single-thread state machine: this module is that   *)
(* machine.  The shared run allocator and the per-thread block caches are  *)
(* MemCtxBackend.tla.                                                      *)
(*                                                                         *)
(* What runs: one qexec_execute_query () (exec context E1) executing a     *)
(* nested-loop join -- an outer scan O and an inner scan I, each with a    *)
(* scan context (GENERAL) and a row context (ROW) when its data filter is  *)
(* eligible (scan_memctx_start ()), and a page batch plan context P under  *)
(* E1.  From an inner row the projection may run a nested                  *)
(* qexec_execute_query () (a stored procedure's statement: exec context    *)
(* E2, one scan N with its own row context), up to MaxNest times, on the   *)
(* same XASL clone each time.                                              *)
(*                                                                         *)
(* The inner filter's operands are chosen by Init (ops):                   *)
(*   attrFlat   an inner column of a flat type, read lazily in the window  *)
(*   arithFlat  an arithmetic node with a flat result (kept by the node    *)
(*              until its next evaluation, cleared after the rewind)       *)
(*   constColl  TYPE_CONSTANT of a collection domain: a column of the      *)
(*              outer row (the CTP bug_bts_7769 shape)                     *)
(*   constNull  TYPE_CONSTANT whose domain is DB_TYPE_NULL (type unknown   *)
(*              at compile time) holding such a collection at run time     *)
(*   dbvalColl  a plan constant collection (unpacked when the XASL loads)  *)
(* A collection the outer row holds keeps its disk image until its first   *)
(* access (set_tform_disk_set ()); the unpacked image belongs to the       *)
(* value, i.e. to the OUTER row, which outlives every inner row.           *)
(*                                                                         *)
(* FIX_RULE  : eval_row_ctx_regu_ok () takes TYPE_CONSTANT only with a     *)
(*             flat domain (3ca889a4b).  FALSE = 59f29ae3b.                *)
(* FIX_GUARD : set_tform_disk_set () unpacks with the current context      *)
(*             switched off (3ca889a4b).  FALSE = 59f29ae3b.               *)
(* SERIAL_CHECK : scan_memctx_is_current () also compares the execution    *)
(*             context's per-thread serial (code: TRUE; FALSE = mutation). *)
(* EXC       : a C++ exception may leave a predicate evaluation; it        *)
(*             unwinds to the scope_exit of the nearest qexec_execute_query*)
(*             and is assumed caught right above it (code has no such      *)
(*             catch: an escaping exception would terminate the server).   *)
(*                                                                         *)
(* A region names where a value's memory is: the private heap, or a       *)
(* context incarnation (its serial) at a reset epoch.  A ROW context's     *)
(* reset bumps its epoch; a delete kills the incarnation.  Reading a       *)
(* value whose region is gone is a use after release.  README.md maps     *)
(* every action to file:line at 3ca889a4b.                                 *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    FIX_RULE,      \* TYPE_CONSTANT needs a flat domain (eval_row_ctx_regu_ok)
    FIX_GUARD,     \* set_tform_disk_set () switches the current context off
    SERIAL_CHECK,  \* scan_memctx_is_current () compares the serial
    EXC,           \* an exception may leave a predicate evaluation
    NRowsO,        \* outer rows
    NRowsI,        \* inner rows per outer row
    MaxNest        \* nested executions run from inner rows

ASSUME FIX_RULE \in BOOLEAN /\ FIX_GUARD \in BOOLEAN /\ SERIAL_CHECK \in BOOLEAN /\ EXC \in BOOLEAN
ASSUME NRowsO \in Nat /\ NRowsI \in Nat /\ MaxNest \in Nat

NoCtx == "none"
Ctx == {"E1", "SO", "RO", "SI", "RI", "P", "E2", "SN", "RN"}
Parent == [c \in Ctx |->
             CASE c = "E1" -> NoCtx [] c = "SO" -> "E1" [] c = "RO" -> "SO"
               [] c = "SI" -> "E1" [] c = "RI" -> "SI" [] c = "P" -> "E1"
               [] c = "E2" -> NoCtx [] c = "SN" -> "E2" [] c = "RN" -> "SN"]
IsRow(c) == c \in {"RO", "RI", "RN"}
Subtree(c) == {d \in Ctx : d = c \/ Parent[d] = c
                           \/ (Parent[d] /= NoCtx /\ Parent[Parent[d]] = c)}

Scans == {"O", "I", "N"}
SC == [s \in Scans |-> CASE s = "O" -> "SO" [] s = "I" -> "SI" [] s = "N" -> "SN"]
RC == [s \in Scans |-> CASE s = "O" -> "RO" [] s = "I" -> "RI" [] s = "N" -> "RN"]

Ops == {"attrFlat", "arithFlat", "constColl", "constNull", "dbvalColl"}
(* eval_row_ctx_regu_ok (): TYPE_DBVAL/POS_VALUE always; TYPE_CONSTANT without
   a subquery -- with FIX_RULE only when its domain is flat (DB_TYPE_NULL is flat);
   a flat attribute; an arithmetic node with a flat domain and a varying operand *)
OpOk(op) == IF op = "constColl" THEN ~FIX_RULE ELSE TRUE

(* regions *)
Rg(t, c, s, e) == [t |-> t, c |-> c, s |-> s, e |-> e]
NoneR == Rg("none", NoCtx, 0, 0)
HeapR == Rg("heap", NoCtx, 0, 0)
DiskR == Rg("disk", NoCtx, 0, 0)

NoScan == [ctx |-> NoCtx, q |-> NoCtx, qs |-> 0, cs |-> 0, rs |-> 0]
NoPlan == [st |-> "none", ctx |-> NoCtx, ps |-> 0, arr |-> NoneR]

VARIABLES
    pc,          \* where the thread is (README.md: pc -> code)
    ops,         \* the inner data filter's operands
    oElig,       \* the outer data filter is eligible
    usePlan,     \* the outer heap scan builds a page batch plan
    planBig,     \* a plan array outgrows memctx_bypass_size (1 MiB)
    st,          \* context -> "none" | "live" | "dead" (its latest incarnation)
    ser,         \* context -> serial of its latest incarnation (MEMCTX.serial)
    ep,          \* context -> reset epoch (ROW: memctx_reset ())
    pser,        \* context -> its parent's serial when it was created
    counter,     \* MEMCTX_THREAD.serial_counter
    live,        \* MEMCTX_THREAD.live_contexts
    cur,         \* MEMCTX_THREAD.current
    qry,         \* MEMCTX_THREAD.query
    saved1,      \* qexec_execute_query (E1): memctx_saved_query/current, live before
    saved2,      \* the nested qexec_execute_query (E2): the same
    wRow,        \* eval_data_filter () of the inner scan: row_ctx
    wSave,       \*   ... and saved_ctx
    wRowN,       \* eval_data_filter () of the nested scan: row_ctx
    wSaveN,      \*   ... and saved_ctx
    scanRec,     \* scan -> SCAN_ID.memctx_scan/memctx_row (+ incarnations), memctx_query, memctx_serial
    o, i, nest,  \* outer row, inner row, nested executions run
    ov,          \* the outer row's collection value (val_list slot): its image
    attrI,       \* the inner attribute cache slot value (attrFlat)
    arithI,      \* the inner arithmetic node's value (arithFlat)
    attrN,       \* the nested scan's attribute cache slot value
    plan,        \* the page batch plan: [st, ctx, ps (P serial), arr (its arrays' memory)]
    uaf,         \* a value was read after its memory was released
    useDead,     \* a dead (or other) context incarnation was reset or switched to
    dbl,         \* a context was deleted twice (or a stale incarnation was deleted)
    delCur,      \* the current context was deleted (memctx_delete (): a debug build asserts)
    badFree,     \* a GENERAL chunk was freed after its context released it
    clash,       \* model check: a context id was reused while its incarnation lived
    liveBad      \* assert (live_contexts == memctx_live_before) at an execution's end

shape == <<ops, oElig, usePlan, planBig>>
ctxv == <<st, ser, ep, pser, counter, live>>
thr == <<cur, qry, saved1, saved2, wRow, wSave, wRowN, wSaveN>>
scanv == <<scanRec, o, i, nest>>
vals == <<ov, attrI, arithI, attrN, plan>>
flags == <<uaf, useDead, dbl, delCur, badFree, clash, liveBad>>
vars == <<pc, shape, ctxv, thr, scanv, vals, flags>>

InnerElig == ops /= {} /\ \A op \in ops : OpOk(op)
NeedsOV == ops \cap {"constColl", "constNull"} /= {}

CtxR(c) == Rg("ctx", c, ser[c], ep[c])
Valid(r) == r.t /= "ctx" \/ (st[r.c] = "live" /\ ser[r.c] = r.s /\ ep[r.c] = r.e)
(* reading the memory (a deep clear walks a collection) *)
Gone(r) == r.t = "ctx" /\ ~Valid(r)
(* db_private_free () by address: a ROW pointer is left for the reset (no-op), a GENERAL chunk
   goes to its context's free list -- whose block must still be the context's *)
BadFree(r) == r.t = "ctx" /\ ~IsRow(r.c) /\ ~Valid(r)
(* db_private_alloc (): the current context when there is one, else the private heap *)
Alloc == IF cur = NoCtx THEN HeapR ELSE CtxR(cur)

RowOf(s) == IF scanRec[s].ctx = NoCtx THEN NoCtx ELSE RC[s]
(* scan_memctx_is_current () *)
IsCur(s) == /\ qry /= NoCtx
            /\ scanRec[s].q = qry
            /\ (SERIAL_CHECK => ser[qry] = scanRec[s].qs)

-----------------------------------------------------------------------------
(* building blocks *)

(* memctx_delete (c) of the incarnation s: the live subtree goes, children first *)
DeleteCtx(c, s) ==
    IF st[c] /= "live" \/ ser[c] /= s
    THEN /\ dbl' = TRUE
         /\ UNCHANGED <<st, live, cur, qry, delCur>>
    ELSE LET D == {d \in Subtree(c) : st[d] = "live"} IN
         /\ st' = [d \in Ctx |-> IF d \in D THEN "dead" ELSE st[d]]
         /\ live' = live - Cardinality(D)
         /\ delCur' = (delCur \/ cur \in D)
         /\ cur' = IF cur \in D THEN NoCtx ELSE cur
         /\ qry' = IF qry \in D THEN NoCtx ELSE qry
         /\ UNCHANGED dbl

(* memctx_reset () of the row context the scan holds (incarnation s) *)
ResetRow(c, s) ==
    IF c = NoCtx THEN UNCHANGED <<ep, useDead>>
    ELSE IF st[c] /= "live" \/ ser[c] /= s
    THEN /\ useDead' = TRUE
         /\ UNCHANGED ep
    ELSE /\ ep' = [ep EXCEPT ![c] = ep[c] + 1]
         /\ UNCHANGED useDead

(* the create part of scan_memctx_start (): scan context under ts->query, row context under it *)
CreateScan(s, okS, okR) ==
    LET sc == SC[s]
        rc == RC[s]
    IN
    /\ clash' = (clash \/ st[sc] = "live" \/ st[rc] = "live" \/ Parent[sc] /= qry)
    /\ UNCHANGED ep
    /\ IF ~okS
       THEN /\ scanRec' = [scanRec EXCEPT ![s] = NoScan]
            /\ UNCHANGED <<st, ser, pser, counter, live>>
       ELSE IF ~okR
       THEN \* the row context failed: the scan context is deleted again
            /\ st' = [st EXCEPT ![sc] = "dead"]
            /\ ser' = [ser EXCEPT ![sc] = counter + 1]
            /\ pser' = [pser EXCEPT ![sc] = ser[qry]]
            /\ counter' = counter + 1
            /\ UNCHANGED live
            /\ scanRec' = [scanRec EXCEPT ![s] = NoScan]
       ELSE /\ st' = [st EXCEPT ![sc] = "live", ![rc] = "live"]
            /\ ser' = [ser EXCEPT ![sc] = counter + 1, ![rc] = counter + 2]
            /\ pser' = [pser EXCEPT ![sc] = ser[qry], ![rc] = counter + 1]
            /\ counter' = counter + 2
            /\ live' = live + 2
            /\ scanRec' = [scanRec EXCEPT ![s] = [ctx |-> sc, q |-> qry, qs |-> ser[qry],
                                                  cs |-> counter + 1, rs |-> counter + 2]]

(* scan_memctx_start (): el = the data filter is eligible *)
ScanStart(s, el) ==
    LET r == scanRec[s] IN
    IF r.ctx /= NoCtx /\ IsCur(s)
    THEN \* a rescan keeps what it has: it must still be the live incarnation it made
         /\ useDead' = (useDead \/ st[r.ctx] /= "live" \/ ser[r.ctx] /= r.cs
                                \/ st[RC[s]] /= "live" \/ ser[RC[s]] /= r.rs)
         /\ UNCHANGED <<scanRec, st, ser, ep, pser, counter, live, clash>>
    ELSE IF qry = NoCtx \/ ~el
    THEN \* forgotten (made for an execution that is over), and no context now
         /\ scanRec' = [scanRec EXCEPT ![s] = NoScan]
         /\ UNCHANGED <<st, ser, ep, pser, counter, live, clash, useDead>>
    ELSE /\ \E okS, okR \in BOOLEAN : CreateScan(s, okS, okR)
         /\ UNCHANGED useDead

(* scan_memctx_close () *)
ScanClose(s) ==
    LET r == scanRec[s] IN
    /\ scanRec' = [scanRec EXCEPT ![s] = NoScan]
    /\ IF r.ctx /= NoCtx /\ IsCur(s)
       THEN DeleteCtx(r.ctx, r.cs)
       ELSE UNCHANGED <<st, live, cur, qry, dbl, delCur>>

-----------------------------------------------------------------------------
Init ==
    /\ ops \in SUBSET Ops
    /\ oElig \in BOOLEAN
    /\ usePlan \in BOOLEAN
    /\ planBig \in (IF usePlan THEN BOOLEAN ELSE {FALSE})
    /\ pc = "idle"
    /\ st = [c \in Ctx |-> "none"]
    /\ ser = [c \in Ctx |-> 0]
    /\ ep = [c \in Ctx |-> 0]
    /\ pser = [c \in Ctx |-> 0]
    /\ counter = 0
    /\ live = 0
    /\ cur = NoCtx
    /\ qry = NoCtx
    /\ saved1 = [q |-> NoCtx, c |-> NoCtx, l |-> 0]
    /\ saved2 = [q |-> NoCtx, c |-> NoCtx, l |-> 0]
    /\ wRow = NoCtx /\ wSave = NoCtx /\ wRowN = NoCtx /\ wSaveN = NoCtx
    /\ scanRec = [s \in Scans |-> NoScan]
    /\ o = 0 /\ i = 0 /\ nest = 0
    /\ ov = NoneR /\ attrI = NoneR /\ arithI = NoneR /\ attrN = NoneR
    /\ plan = NoPlan
    /\ uaf = FALSE /\ useDead = FALSE /\ dbl = FALSE /\ delCur = FALSE
    /\ badFree = FALSE /\ clash = FALSE /\ liveBad = FALSE

(* qexec_execute_query (): save query/current, memctx_init (&exec_ctx), query = exec, current = NULL *)
ExecBegin ==
    /\ pc = "idle"
    /\ saved1' = [q |-> qry, c |-> cur, l |-> live]
    /\ clash' = (clash \/ st["E1"] = "live")
    /\ st' = [st EXCEPT !["E1"] = "live"]
    /\ ser' = [ser EXCEPT !["E1"] = counter + 1]
    /\ counter' = counter + 1
    /\ live' = live + 1
    /\ qry' = "E1"
    /\ cur' = NoCtx
    /\ pc' = "o_open"
    /\ UNCHANGED <<shape, ep, pser, saved2, wRow, wSave, wRowN, wSaveN, scanv, vals,
                   uaf, useDead, dbl, delCur, badFree, liveBad>>

(* scan_start_scan () of the outer scan -> scan_memctx_start () *)
OuterOpen ==
    /\ pc = "o_open"
    /\ ScanStart("O", oElig)
    /\ pc' = "o_plan"
    /\ UNCHANGED <<shape, thr, o, i, nest, vals, uaf, dbl, delCur, badFree, liveBad>>

(* expr_batch_plan_build (): the plan's context under ts->query, the plan and its arrays in it;
   an array above memctx_bypass_size (eb_plan_alloc ()), or one eb_grow ()'s realloc moved past
   it, is on the private heap *)
PlanBuild ==
    /\ pc = "o_plan"
    /\ IF usePlan
       THEN \E ok \in BOOLEAN :
              IF ok
              THEN /\ clash' = (clash \/ st["P"] = "live")
                   /\ st' = [st EXCEPT !["P"] = "live"]
                   /\ ser' = [ser EXCEPT !["P"] = counter + 1]
                   /\ pser' = [pser EXCEPT !["P"] = ser[qry]]
                   /\ counter' = counter + 1
                   /\ live' = live + 1
                   /\ plan' = [st |-> "built", ctx |-> "P", ps |-> counter + 1,
                               arr |-> IF planBig THEN HeapR ELSE Rg("ctx", "P", counter + 1, ep["P"])]
              ELSE \* no context: the plan and its arrays on the private heap
                   /\ plan' = [st |-> "built", ctx |-> NoCtx, ps |-> 0, arr |-> HeapR]
                   /\ UNCHANGED <<st, ser, pser, counter, live, clash>>
       ELSE UNCHANGED <<plan, st, ser, pser, counter, live, clash>>
    /\ pc' = "o_row"
    /\ UNCHANGED <<shape, ep, thr, scanv, ov, attrI, arithI, attrN,
                   uaf, useDead, dbl, delCur, badFree, liveBad>>

(* the next outer row: eval_data_filter () of the outer scan (rewind its row context, evaluate,
   switch back), then fetch_val_list (); the previous row's collection is cleared first (its
   pr_clear_value () walks the elements) and the new one keeps its disk image *)
OuterNext ==
    /\ pc = "o_row"
    /\ o < NRowsO
    /\ o' = o + 1
    /\ i' = 0
    /\ ResetRow(RowOf("O"), scanRec["O"].rs)
    /\ uaf' = (uaf \/ (NeedsOV /\ Gone(ov)))
    /\ ov' = IF NeedsOV THEN DiskR ELSE NoneR
    /\ pc' = "i_open"
    /\ UNCHANGED <<shape, st, ser, pser, counter, live, thr, scanRec, nest,
                   attrI, arithI, attrN, plan, dbl, delCur, badFree, clash, liveBad>>

OuterDone ==
    /\ pc = "o_row"
    /\ o = NRowsO
    /\ pc' = "close_o"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, vals, flags>>

(* scan_start_scan () of the inner scan, once per outer row (a rescan) *)
InnerOpen ==
    /\ pc = "i_open"
    /\ ScanStart("I", InnerElig)
    /\ pc' = "i_row"
    /\ UNCHANGED <<shape, thr, o, i, nest, vals, uaf, dbl, delCur, badFree, liveBad>>

(* eval_data_filter () of the inner scan, up to the switch: heap_attrinfo_read_dbvalues_lazy ()
   clears the previous row's attribute value (before the rewind), memctx_reset (row_ctx),
   saved_ctx = switch (row_ctx) *)
InnerEnter ==
    /\ pc = "i_row"
    /\ i < NRowsI
    /\ i' = i + 1
    /\ badFree' = (badFree \/ BadFree(attrI))
    /\ attrI' = NoneR
    /\ ResetRow(RowOf("I"), scanRec["I"].rs)
    /\ wRow' = RowOf("I")
    /\ wSave' = cur
    /\ cur' = IF RowOf("I") /= NoCtx THEN RowOf("I") ELSE cur
    /\ pc' = "i_eval"
    /\ UNCHANGED <<shape, st, ser, pser, counter, live, qry, saved1, saved2, wRowN, wSaveN,
                   scanRec, o, nest, ov, arithI, attrN, plan, uaf, dbl, delCur, clash, liveBad>>

(* the evaluation (expr_scan_pred_eval () / pr_eval_fnc): every allocation takes the current
   context.  attrFlat: the lazy read of the column.  arithFlat: the node clears its previous value
   (fetch_arith_node_resolve (), after the rewind: a free by address) and keeps a new one.
   constColl/constNull: the outer collection's first access unpacks its disk image
   (set_get_setobj () -> set_tform_disk_set () -> or_get_set ()), then the elements are read
   (eval_some_eval ()).  bigA/bigR: a value above memctx_bypass_size, or one realloc moved past it:
   the private heap *)
InnerEval ==
    /\ pc = "i_eval"
    /\ \E bigA, bigR \in BOOLEAN :
         LET ovImg == IF NeedsOV /\ ov.t = "disk"
                      THEN (IF FIX_GUARD THEN HeapR ELSE Alloc)
                      ELSE ov
         IN
         /\ attrI' = IF "attrFlat" \in ops THEN (IF bigA THEN HeapR ELSE Alloc) ELSE attrI
         /\ arithI' = IF "arithFlat" \in ops THEN (IF bigR THEN HeapR ELSE Alloc) ELSE arithI
         /\ badFree' = (badFree \/ ("arithFlat" \in ops /\ BadFree(arithI)))
         /\ ov' = ovImg
         /\ uaf' = (uaf \/ (NeedsOV /\ Gone(ovImg)))
    /\ pc' = "i_exit"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, attrN, plan, useDead, dbl, delCur, clash, liveBad>>

(* a C++ exception out of the evaluation: the switch back is skipped *)
InnerThrow ==
    /\ EXC
    /\ pc = "i_eval"
    /\ pc' = "unwind1"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, vals, flags>>

(* switch (row_ctx->ts, saved_ctx): also when the evaluation returned V_ERROR *)
InnerExit ==
    /\ pc = "i_exit"
    /\ cur' = IF wRow /= NoCtx THEN wSave ELSE cur
    /\ pc' = "i_proj"
    /\ UNCHANGED <<shape, ctxv, qry, saved1, saved2, wRow, wSave, wRowN, wSaveN, scanv, vals, flags>>

(* after the filter, outside the window: the next inner row; the projection or the inner scan's
   key range may read the outer collection first (unpacked on the private heap) *)
InnerNext ==
    /\ pc = "i_proj"
    /\ \E touch \in BOOLEAN :
         /\ ov' = IF touch /\ NeedsOV /\ ov.t = "disk" THEN HeapR ELSE ov
         /\ uaf' = (uaf \/ (touch /\ NeedsOV /\ Gone(ov)))
    /\ pc' = "i_row"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, attrI, arithI, attrN, plan,
                   useDead, dbl, delCur, badFree, clash, liveBad>>

(* scan_end_scan () of the inner scan: no reset (the last row may still be read) *)
InnerDone ==
    /\ pc = "i_row"
    /\ i = NRowsI
    /\ pc' = "o_proj"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, vals, flags>>

(* qexec_end_one_iteration () of the outer row after its inner scan: reads the outer collection *)
OuterProj ==
    /\ pc = "o_proj"
    /\ ov' = IF NeedsOV /\ ov.t = "disk" THEN HeapR ELSE ov
    /\ uaf' = (uaf \/ (NeedsOV /\ Gone(ov)))
    /\ pc' = "o_row"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, attrI, arithI, attrN, plan,
                   useDead, dbl, delCur, badFree, clash, liveBad>>

(* an error or an interrupt between rows: qexec_execute_mainblock () fails and
   qexec_execute_query () goes on to qexec_clear_xasl () *)
Err ==
    /\ pc \in {"o_row", "i_row", "i_proj", "o_proj"}
    /\ pc' = "close_o"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, vals, flags>>

(* qexec_clear_xasl () -> scan_close_scan () -> scan_memctx_close () *)
CloseO ==
    /\ pc = "close_o"
    /\ ScanClose("O")
    /\ pc' = "close_i"
    /\ UNCHANGED <<shape, ser, ep, pser, counter, saved1, saved2, wRow, wSave, wRowN, wSaveN,
                   o, i, nest, vals, uaf, useDead, badFree, clash, liveBad>>

CloseI ==
    /\ pc = "close_i"
    /\ ScanClose("I")
    /\ pc' = "clear"
    /\ UNCHANGED <<shape, ser, ep, pser, counter, saved1, saved2, wRow, wSave, wRowN, wSaveN,
                   o, i, nest, vals, uaf, useDead, badFree, clash, liveBad>>

(* the rest of qexec_clear_xasl (): heap_attrinfo_end () of the inner and the outer caches (after
   the scans closed: a free by address of the flat value, a walk of the collection), the nodes'
   values (pr_clear_value () of a flat value: a free by address) *)
Clear ==
    /\ pc = "clear"
    /\ badFree' = (badFree \/ BadFree(attrI) \/ BadFree(arithI))
    /\ uaf' = (uaf \/ Gone(ov))
    /\ attrI' = NoneR
    /\ arithI' = NoneR
    /\ ov' = NoneR
    /\ pc' = "clear_plan"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, attrN, plan, useDead, dbl, delCur, clash, liveBad>>

(* qexec_clear_access_spec_list () -> scan_batch_keep_free () -> expr_batch_plan_free ():
   with a context, the plan (a chunk of it) is read, the context deleted, and only a foreign
   representation's arrays freed one by one; without one, every array is freed *)
ClearPlan ==
    /\ pc = "clear_plan"
    /\ IF plan.st = "built" /\ plan.ctx /= NoCtx
       THEN /\ uaf' = (uaf \/ ~(st["P"] = "live" /\ ser["P"] = plan.ps))
            /\ DeleteCtx("P", plan.ps)
            /\ plan' = [plan EXCEPT !.st = "freed", !.ctx = NoCtx,
                                    !.arr = IF plan.arr.t = "heap" THEN plan.arr ELSE NoneR]
       ELSE IF plan.st = "built"
       THEN /\ plan' = [plan EXCEPT !.st = "freed", !.arr = NoneR]
            /\ UNCHANGED <<st, live, cur, qry, dbl, delCur, uaf>>
       ELSE UNCHANGED <<plan, st, live, cur, qry, dbl, delCur, uaf>>
    /\ pc' = "x_end"
    /\ UNCHANGED <<shape, ser, ep, pser, counter, saved1, saved2, wRow, wSave, wRowN, wSaveN,
                   scanv, ov, attrI, arithI, attrN, useDead, badFree, clash, liveBad>>

(* the scope_exit memctx_end of qexec_execute_query (): memctx_delete (&exec_ctx) (children first),
   assert live_contexts, restore query and current, memctx_thread_trim () when outermost
   (MemCtxBackend).  On the exception path (unwind1) qexec_clear_xasl () was skipped. *)
ExecEnd ==
    /\ pc \in {"x_end", "unwind1"}
    /\ LET D == {d \in Subtree("E1") : st[d] = "live"} IN
       /\ st' = [d \in Ctx |-> IF d \in D THEN "dead" ELSE st[d]]
       /\ live' = live - Cardinality(D)
       /\ dbl' = (dbl \/ st["E1"] /= "live")
       /\ delCur' = (delCur \/ cur \in D)
       /\ liveBad' = (liveBad \/ live - Cardinality(D) /= saved1.l)
    /\ qry' = saved1.q
    /\ cur' = saved1.c
    /\ pc' = "done"
    /\ UNCHANGED <<shape, ser, ep, pser, counter, saved1, saved2, wRow, wSave, wRowN, wSaveN,
                   scanv, vals, uaf, useDead, badFree, clash>>

-----------------------------------------------------------------------------
(* the nested qexec_execute_query () run from an inner row's projection (outside the window) *)

NestBegin ==
    /\ pc = "i_proj"
    /\ nest < MaxNest
    /\ nest' = nest + 1
    /\ saved2' = [q |-> qry, c |-> cur, l |-> live]
    /\ clash' = (clash \/ st["E2"] = "live")
    /\ st' = [st EXCEPT !["E2"] = "live"]
    /\ ser' = [ser EXCEPT !["E2"] = counter + 1]
    /\ counter' = counter + 1
    /\ live' = live + 1
    /\ qry' = "E2"
    /\ cur' = NoCtx
    /\ pc' = "n_open"
    /\ UNCHANGED <<shape, ep, pser, saved1, wRow, wSave, wRowN, wSaveN, scanRec, o, i, vals,
                   uaf, useDead, dbl, delCur, badFree, liveBad>>

NestOpen ==
    /\ pc = "n_open"
    /\ ScanStart("N", TRUE)
    /\ pc' = "n_row"
    /\ UNCHANGED <<shape, thr, o, i, nest, vals, uaf, dbl, delCur, badFree, liveBad>>

NestEnter ==
    /\ pc = "n_row"
    /\ badFree' = (badFree \/ BadFree(attrN))
    /\ attrN' = NoneR
    /\ ResetRow(RowOf("N"), scanRec["N"].rs)
    /\ wRowN' = RowOf("N")
    /\ wSaveN' = cur
    /\ cur' = IF RowOf("N") /= NoCtx THEN RowOf("N") ELSE cur
    /\ pc' = "n_eval"
    /\ UNCHANGED <<shape, st, ser, pser, counter, live, qry, saved1, saved2, wRow, wSave,
                   scanv, ov, attrI, arithI, plan, uaf, dbl, delCur, clash, liveBad>>

NestEval ==
    /\ pc = "n_eval"
    /\ \E big \in BOOLEAN : attrN' = IF big THEN HeapR ELSE Alloc
    /\ pc' = "n_exit"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, ov, attrI, arithI, plan, flags>>

NestThrow ==
    /\ EXC
    /\ pc = "n_eval"
    /\ pc' = "n_unwind"
    /\ UNCHANGED <<shape, ctxv, thr, scanv, vals, flags>>

NestExit ==
    /\ pc = "n_exit"
    /\ cur' = IF wRowN /= NoCtx THEN wSaveN ELSE cur
    /\ pc' = "n_close"
    /\ UNCHANGED <<shape, ctxv, qry, saved1, saved2, wRow, wSave, wRowN, wSaveN, scanv, vals, flags>>

(* the nested statement's qexec_clear_xasl (): close its scan, end its attribute cache *)
NestClose ==
    /\ pc = "n_close"
    /\ ScanClose("N")
    /\ badFree' = (badFree \/ BadFree(attrN))
    /\ attrN' = NoneR
    /\ pc' = "n_end"
    /\ UNCHANGED <<shape, ser, ep, pser, counter, saved1, saved2, wRow, wSave, wRowN, wSaveN,
                   o, i, nest, ov, attrI, arithI, plan, uaf, useDead, clash, liveBad>>

(* the nested scope_exit: delete E2, restore the caller's query and current, no trim *)
NestEnd ==
    /\ pc \in {"n_end", "n_unwind"}
    /\ LET D == {d \in Subtree("E2") : st[d] = "live"} IN
       /\ st' = [d \in Ctx |-> IF d \in D THEN "dead" ELSE st[d]]
       /\ live' = live - Cardinality(D)
       /\ dbl' = (dbl \/ st["E2"] /= "live")
       /\ delCur' = (delCur \/ cur \in D)
       /\ liveBad' = (liveBad \/ live - Cardinality(D) /= saved2.l)
    /\ qry' = saved2.q
    /\ cur' = saved2.c
    /\ pc' = "i_row"
    /\ UNCHANGED <<shape, ser, ep, pser, counter, saved1, saved2, wRow, wSave, wRowN, wSaveN,
                   scanv, vals, uaf, useDead, badFree, clash>>

Done ==
    /\ pc = "done"
    /\ UNCHANGED vars

Next ==
    \/ ExecBegin \/ OuterOpen \/ PlanBuild \/ OuterNext \/ OuterDone
    \/ InnerOpen \/ InnerEnter \/ InnerEval \/ InnerThrow \/ InnerExit \/ InnerNext \/ InnerDone
    \/ OuterProj \/ Err \/ CloseO \/ CloseI \/ Clear \/ ClearPlan \/ ExecEnd
    \/ NestBegin \/ NestOpen \/ NestEnter \/ NestEval \/ NestThrow \/ NestExit \/ NestClose \/ NestEnd
    \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

-----------------------------------------------------------------------------
(* properties *)

Frame1 == {"o_open", "o_plan", "o_row", "i_open", "i_row", "i_proj", "o_proj",
           "close_o", "close_i", "clear", "clear_plan", "x_end"}
Frame2 == {"n_open", "n_row", "n_close", "n_end"}

TypeOK ==
    /\ st \in [Ctx -> {"none", "live", "dead"}]
    /\ cur \in Ctx \cup {NoCtx}
    /\ qry \in Ctx \cup {NoCtx}
    /\ live \in Nat

(* a value held beyond its row is never read after its memory was rewound or released
   (the CTP bug_bts_7769 class) *)
NoUseAfterRelease == ~uaf

(* no reset or window on a dead context incarnation *)
NoDeadContextUse == ~useDead

(* every context is deleted once, by its owner, and a stale incarnation is never deleted *)
DeleteOnce == ~dbl

(* children before the parent: a live context's parent is the live incarnation it was made under *)
NoOrphan == \A c \in Ctx : st[c] = "live" /\ Parent[c] /= NoCtx
                           => st[Parent[c]] = "live" /\ ser[Parent[c]] = pser[c]

(* MEMCTX_THREAD.live_contexts, and the assert at each execution's end *)
LiveCount == ~liveBad /\ live = Cardinality({c \in Ctx : st[c] = "live"})

(* db_private_alloc () never takes from a dead context, nor from a non-row one *)
CurrentSound == cur = NoCtx \/ (st[cur] = "live" /\ IsRow(cur))

(* the current context is the window's row context inside a window, NULL anywhere else in an
   execution, and what it was before once the execution is over -- on every path *)
CurrentRestored ==
    /\ pc \in {"i_eval", "i_exit"} => cur = wRow
    /\ pc \in {"n_eval", "n_exit"} => cur = wRowN
    /\ pc \in Frame1 => cur = NoCtx /\ qry = "E1"
    /\ pc \in Frame2 => cur = NoCtx /\ qry = "E2"
    /\ pc \in {"idle", "done"} => cur = NoCtx /\ qry = NoCtx

NoBadFree == ~badFree
ModelSound == ~clash

(* memctx_delete () of the current context: release resets current, a debug build asserts *)
NoDeleteOfCurrent == ~delCur

(* at the end of the request every context is gone *)
AllDeletedAtEnd == pc = "done" => live = 0 /\ \A c \in Ctx : st[c] /= "live"

(* every private heap block a value took was freed by its holder before the request ends
   (db_clear_private_heap () would reclaim it, a debug build's resource tracker asserts) *)
NoHeapLeftAtEnd == pc = "done" => \A r \in {attrI, arithI, ov, attrN} : r.t /= "heap"
NoPlanHeapLeft == pc = "done" => plan.arr.t /= "heap"

Ends == <>(pc = "done")
=============================================================================
