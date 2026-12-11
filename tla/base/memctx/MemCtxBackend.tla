--------------------------- MODULE MemCtxBackend ---------------------------
(***************************************************************************)
(* CBRD-28848 phase 1: the block backend of memory contexts, several      *)
(* threads (memory_context.c at 3ca889a4b).                                *)
(*                                                                         *)
(* One address range of NSlots slots is shared by every thread.  A run is *)
(* [s, n, k]: n slots from slot s, of kind k ("R" ROW, "G" GENERAL); its  *)
(* header (MEMCTX_BLOCK) sits in its first slot and keeps the kind the    *)
(* run first served (memory_context.h).  Free runs live in the range's    *)
(* lists by kind under memctx_Backend_lock; fresh slots come from the high *)
(* water mark; when it is used up the runs of the asked kind are          *)
(* coalesced (memctx_coalesce ()) and the search retried.                 *)
(*                                                                         *)
(* A thread runs queries (outermost qexec_execute_query (); one nested    *)
(* execution level).  Its contexts take runs (memctx_block_get (): the    *)
(* thread's kept cache by exact kind and length, then its pending list,   *)
(* then the range) and release them (memctx_block_put (): kept while the  *)
(* cache stays within Cap, else pending; past FlushHi the longest pending *)
(* runs go back down to FlushHi \div 2; a run longer than MaxRun goes     *)
(* back at once).  A run goes back to the range in two steps:             *)
(* MADV_DONTNEED (its pages, header included, read as zero) and, under    *)
(* the lock, the push onto the free list.  The end of the outermost       *)
(* execution trims: every pending run goes back, then the thread's        *)
(* accounting deltas are added to the server totals.                      *)
(*                                                                         *)
(* A value of a ROW run may be freed late, by any thread, any time after  *)
(* the run was released (memory_context.h: "always finds a ROW header and *)
(* does nothing"; memctx_global_put (): "finds MEMCTX_KIND_NONE").  Such a *)
(* free reads the header at the start slot of the run the value was in    *)
(* (memctx_block_of () masks the pointer to its slot).                    *)
(*                                                                         *)
(* COALESCE_ROW: memctx_coalesce () also merges ROW runs (code: TRUE).    *)
(* Sizes are in slots; README.md maps every action to file:line.          *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS
    Threads,       \* the threads
    NSlots,        \* slots in the reserved range
    MaxRun,        \* MEMCTX_CACHE_MAX_RUN: longest run a thread keeps
    Cap,           \* memctx_thread_cache_size, in slots
    FlushHi,       \* MEMCTX_PENDING_FLUSH_BYTES, in slots (a flush goes down to half)
    Batch,         \* MEMCTX_ACCOUNT_BATCH, in slots
    Lens,          \* run lengths a context asks for
    MaxGets,       \* runs a query takes at most
    Queries,       \* outermost executions per thread
    MaxNest,       \* nested executions per query
    COALESCE_ROW   \* memctx_coalesce () merges ROW runs too

ASSUME NSlots \in Nat /\ MaxRun \in Nat /\ Cap \in Nat /\ FlushHi \in Nat /\ Batch \in Nat \ {0}
ASSUME Lens \subseteq Nat \ {0} /\ COALESCE_ROW \in BOOLEAN

Kinds == {"R", "G"}
Slots == 0 .. (NSlots - 1)
Run(s, n, k) == [s |-> s, n |-> n, k |-> k]
RunSlots(r) == r.s .. (r.s + r.n - 1)
Depths == {1, 2}

RECURSIVE SumN(_)
SumN(S) == IF S = {} THEN 0 ELSE LET x == CHOOSE x \in S : TRUE IN x.n + SumN(S \ {x})

RECURSIVE SumF(_, _)
SumF(f, S) == IF S = {} THEN 0 ELSE LET t == CHOOSE t \in S : TRUE IN f[t] + SumF(f, S \ {t})

(* memctx_coalesce (k): the maximal stretches of adjacent free runs of one kind *)
Merge(F, k) ==
    LET U == UNION {RunSlots(r) : r \in F}
    IN {Run(a, b - a + 1, k) :
          <<a, b>> \in {p \in U \X U : p[1] <= p[2] /\ (p[1] .. p[2]) \subseteq U
                                       /\ (p[1] - 1) \notin U /\ (p[2] + 1) \notin U}}

(* memctx_flush_pending (): the longest runs first, until no more than target slots are pending *)
FlushSets(P, target) ==
    {F \in SUBSET P :
        /\ SumN(P) - SumN(F) <= target
        /\ \A x \in F, y \in P \ F : x.n >= y.n
        /\ F /= {} => \E x \in F : (\A z \in F : x.n <= z.n) /\ SumN(P) - SumN(F \ {x}) > target}

VARIABLES
    tpc,       \* thread -> "idle" | "run" | "ret_madv" | "ret_push" | "trim" | "done"
    retTo,     \* thread -> where it goes once its runs are back in the range
    depth,     \* thread -> 0 outside an execution, 1 outermost, 2 nested
    nests,     \* thread -> nested executions in this query
    gets,      \* thread -> runs taken in this query
    q,         \* thread -> queries done
    held,      \* thread -> {[r |-> run, d |-> depth]}: runs its contexts hold, by execution level
    cache,     \* thread -> MEMCTX_THREAD.cache (kept runs)
    pending,   \* thread -> MEMCTX_THREAD.pending
    inflight,  \* thread -> runs on their way back to the range (memctx_return_runs ())
    cb,        \* thread -> cached_bytes
    pb,        \* thread -> pending_bytes
    ma,        \* thread -> mem_allocated
    cm,        \* thread -> depth -> kind -> mem_allocated of that context
    dIn,       \* thread -> delta_in_use
    dCa,       \* thread -> delta_cached
    free,      \* kind -> the range's free runs
    hwm,       \* memctx_Backend.hwm
    hdr,       \* slot -> what its first bytes read as: "Z" zero, "R"/"G" a header, "D" user data
    skind,     \* slot -> the kind it first served ("none" before)
    srvIn,     \* memctx_Server_in_use
    srvCa,     \* memctx_Server_cached
    stale,     \* start slots of released ROW runs whose values may still be freed late
    lateBad    \* a late free read something that is neither a ROW header nor zero

tvars == <<tpc, retTo, depth, nests, gets, q, held, cache, pending, inflight, cb, pb, ma, cm, dIn, dCa>>
gvars == <<free, hwm, hdr, skind, srvIn, srvCa, stale, lateBad>>
vars == <<tvars, gvars>>

(* memctx_account (): a delta reaching Batch goes to the server total *)
Acc(d, x) == IF d + x >= Batch \/ d + x <= -Batch THEN 0 ELSE d + x
Spill(d, x) == IF d + x >= Batch \/ d + x <= -Batch THEN d + x ELSE 0

Init ==
    /\ tpc = [t \in Threads |-> "idle"]
    /\ retTo = [t \in Threads |-> "run"]
    /\ depth = [t \in Threads |-> 0]
    /\ nests = [t \in Threads |-> 0]
    /\ gets = [t \in Threads |-> 0]
    /\ q = [t \in Threads |-> 0]
    /\ held = [t \in Threads |-> {}]
    /\ cache = [t \in Threads |-> {}]
    /\ pending = [t \in Threads |-> {}]
    /\ inflight = [t \in Threads |-> {}]
    /\ cb = [t \in Threads |-> 0]
    /\ pb = [t \in Threads |-> 0]
    /\ ma = [t \in Threads |-> 0]
    /\ cm = [t \in Threads |-> [d \in Depths |-> [k \in Kinds |-> 0]]]
    /\ dIn = [t \in Threads |-> 0]
    /\ dCa = [t \in Threads |-> 0]
    /\ free = [k \in Kinds |-> {}]
    /\ hwm = 0
    /\ hdr = [s \in Slots |-> "Z"]
    /\ skind = [s \in Slots |-> "none"]
    /\ srvIn = 0
    /\ srvCa = 0
    /\ stale = {}
    /\ lateBad = FALSE

(* qexec_execute_query () of an outermost execution starts *)
QueryBegin(t) ==
    /\ tpc[t] = "idle"
    /\ q[t] < Queries
    /\ tpc' = [tpc EXCEPT ![t] = "run"]
    /\ depth' = [depth EXCEPT ![t] = 1]
    /\ gets' = [gets EXCEPT ![t] = 0]
    /\ nests' = [nests EXCEPT ![t] = 0]
    /\ UNCHANGED <<retTo, q, held, cache, pending, inflight, cb, pb, ma, cm, dIn, dCa, gvars>>

(* a nested qexec_execute_query () starts / ends (its delete released its runs: no trim) *)
NestBegin(t) ==
    /\ tpc[t] = "run"
    /\ depth[t] = 1
    /\ nests[t] < MaxNest
    /\ depth' = [depth EXCEPT ![t] = 2]
    /\ nests' = [nests EXCEPT ![t] = nests[t] + 1]
    /\ UNCHANGED <<tpc, retTo, gets, q, held, cache, pending, inflight, cb, pb, ma, cm, dIn, dCa, gvars>>

NestEnd(t) ==
    /\ tpc[t] = "run"
    /\ depth[t] = 2
    /\ \A h \in held[t] : h.d /= 2
    /\ depth' = [depth EXCEPT ![t] = 1]
    /\ UNCHANGED <<tpc, retTo, nests, gets, q, held, cache, pending, inflight, cb, pb, ma, cm, dIn, dCa, gvars>>

(* the run b is the context's now: header written (owner, kind), its user memory may hold anything *)
Install(t, b) ==
    /\ hdr' = [s \in Slots |-> IF s = b.s THEN b.k
                               ELSE IF s \in RunSlots(b) THEN "D" ELSE hdr[s]]
    /\ held' = [held EXCEPT ![t] = held[t] \cup {[r |-> b, d |-> depth[t]]}]
    /\ ma' = [ma EXCEPT ![t] = ma[t] + b.n]
    /\ cm' = [cm EXCEPT ![t][depth[t]][b.k] = cm[t][depth[t]][b.k] + b.n]
    /\ gets' = [gets EXCEPT ![t] = gets[t] + 1]

(* memctx_block_get () from the thread's kept or pending runs: no lock *)
GetLocal(t, k, n) ==
    /\ tpc[t] = "run"
    /\ gets[t] < MaxGets
    /\ n <= MaxRun
    /\ \/ \E r \in cache[t] :
            /\ r.k = k /\ r.n = n
            /\ cache' = [cache EXCEPT ![t] = cache[t] \ {r}]
            /\ cb' = [cb EXCEPT ![t] = cb[t] - n]
            /\ UNCHANGED <<pending, pb>>
            /\ Install(t, r)
       \/ /\ ~\E r \in cache[t] : r.k = k /\ r.n = n
          /\ \E r \in pending[t] :
               /\ r.k = k /\ r.n = n
               /\ pending' = [pending EXCEPT ![t] = pending[t] \ {r}]
               /\ pb' = [pb EXCEPT ![t] = pb[t] - n]
               /\ UNCHANGED <<cache, cb>>
               /\ Install(t, r)
    /\ dIn' = [dIn EXCEPT ![t] = Acc(dIn[t], n)]
    /\ dCa' = [dCa EXCEPT ![t] = Acc(dCa[t], -n)]
    /\ srvIn' = srvIn + Spill(dIn[t], n)
    /\ srvCa' = srvCa + Spill(dCa[t], -n)
    /\ UNCHANGED <<tpc, retTo, depth, nests, q, inflight, free, hwm, skind, stale, lateBad>>

(* memctx_block_get () -> memctx_global_get (): one critical section under memctx_Backend_lock --
   the shortest free run of the kind at least n long (split), else fresh slots, else coalesce the
   kind's runs and search again, else none (the caller falls back to the private heap) *)
GetGlobal(t, k, n) ==
    /\ tpc[t] = "run"
    /\ gets[t] < MaxGets
    /\ ~(n <= MaxRun /\ \E r \in cache[t] \cup pending[t] : r.k = k /\ r.n = n)
    /\ LET Fit(F) == {r \in F : r.n >= n}
           Best(F) == {r \in Fit(F) : \A x \in Fit(F) : r.n <= x.n}
           fresh == hwm + n <= NSlots
           canCo == k = "G" \/ COALESCE_ROW
           merged == IF canCo THEN Merge(free[k], k) ELSE free[k]
           Take(F, r) == \* hand out [r.s, n], the rest of r goes back to the list
                         /\ free' = [free EXCEPT ![k] = (F \ {r}) \cup
                                       (IF r.n > n THEN {Run(r.s + n, r.n - n, k)} ELSE {})]
                         /\ Install(t, Run(r.s, n, k))
                         /\ UNCHANGED <<hwm, skind>>
                         /\ dIn' = [dIn EXCEPT ![t] = Acc(dIn[t], n)]
                         /\ srvIn' = srvIn + Spill(dIn[t], n)
       IN
       \/ /\ Fit(free[k]) /= {}
          /\ \E r \in Best(free[k]) : Take(free[k], r)
       \/ /\ Fit(free[k]) = {}
          /\ fresh
          /\ free' = free
          /\ hwm' = hwm + n
          /\ skind' = [s \in Slots |-> IF s \in hwm .. (hwm + n - 1) THEN k ELSE skind[s]]
          /\ Install(t, Run(hwm, n, k))
          /\ dIn' = [dIn EXCEPT ![t] = Acc(dIn[t], n)]
          /\ srvIn' = srvIn + Spill(dIn[t], n)
       \/ /\ Fit(free[k]) = {}
          /\ ~fresh
          /\ Fit(merged) /= {}
          /\ \E r \in Best(merged) : Take(merged, r)
       \/ /\ Fit(free[k]) = {}
          /\ ~fresh
          /\ Fit(merged) = {}
          /\ free' = [free EXCEPT ![k] = merged]
          /\ gets' = [gets EXCEPT ![t] = gets[t] + 1]
          /\ UNCHANGED <<hwm, skind, hdr, held, ma, cm, dIn, srvIn>>
    /\ UNCHANGED <<tpc, retTo, depth, nests, q, cache, pending, inflight, cb, pb, dCa, srvCa, stale, lateBad>>

(* memctx_block_put (): a context of the thread releases one of its runs (a reset, a large chunk's
   free, a delete -- an execution's delete is a sequence of these) *)
Put(t, h) ==
    /\ tpc[t] = "run"
    /\ h \in held[t]
    /\ h.d = depth[t]
    /\ LET r == h.r
           n == r.n
       IN
       /\ held' = [held EXCEPT ![t] = held[t] \ {h}]
       /\ ma' = [ma EXCEPT ![t] = ma[t] - n]
       /\ cm' = [cm EXCEPT ![t][h.d][r.k] = cm[t][h.d][r.k] - n]
       /\ stale' = IF r.k = "R" THEN stale \cup {r.s} ELSE stale
       /\ dIn' = [dIn EXCEPT ![t] = Acc(dIn[t], -n)]
       /\ srvIn' = srvIn + Spill(dIn[t], -n)
       /\ IF n > MaxRun
          THEN \* longer than any cache keeps: back to the range at once
               /\ inflight' = [inflight EXCEPT ![t] = {r}]
               /\ tpc' = [tpc EXCEPT ![t] = "ret_madv"]
               /\ retTo' = [retTo EXCEPT ![t] = "run"]
               /\ UNCHANGED <<cache, pending, cb, pb, dCa, srvCa>>
          ELSE IF cb[t] + n <= Cap
          THEN \* kept
               /\ cache' = [cache EXCEPT ![t] = cache[t] \cup {r}]
               /\ cb' = [cb EXCEPT ![t] = cb[t] + n]
               /\ dCa' = [dCa EXCEPT ![t] = Acc(dCa[t], n)]
               /\ srvCa' = srvCa + Spill(dCa[t], n)
               /\ UNCHANGED <<pending, pb, inflight, tpc, retTo>>
          ELSE LET P1 == pending[t] \cup {r}
                   pb1 == pb[t] + n
                   c1 == Acc(dCa[t], n)
                   s1 == Spill(dCa[t], n)
               IN
               IF pb1 > FlushHi
               THEN \* pending past MEMCTX_PENDING_FLUSH_BYTES: the longest go, down to half
                    \E F \in FlushSets(P1, FlushHi \div 2) :
                      /\ pending' = [pending EXCEPT ![t] = P1 \ F]
                      /\ pb' = [pb EXCEPT ![t] = pb1 - SumN(F)]
                      /\ dCa' = [dCa EXCEPT ![t] = Acc(c1, -SumN(F))]
                      /\ srvCa' = srvCa + s1 + Spill(c1, -SumN(F))
                      /\ inflight' = [inflight EXCEPT ![t] = F]
                      /\ tpc' = [tpc EXCEPT ![t] = "ret_madv"]
                      /\ retTo' = [retTo EXCEPT ![t] = "run"]
                      /\ UNCHANGED <<cache, cb>>
               ELSE /\ pending' = [pending EXCEPT ![t] = P1]
                    /\ pb' = [pb EXCEPT ![t] = pb1]
                    /\ dCa' = [dCa EXCEPT ![t] = c1]
                    /\ srvCa' = srvCa + s1
                    /\ UNCHANGED <<cache, cb, inflight, tpc, retTo>>
    /\ UNCHANGED <<depth, nests, gets, q, free, hwm, hdr, skind, lateBad>>

(* memctx_return_runs (): MADV_DONTNEED of the runs (no lock): their pages, headers included, read as zero *)
RetMadv(t) ==
    /\ tpc[t] = "ret_madv"
    /\ LET Z == UNION {RunSlots(r) : r \in inflight[t]}
       IN hdr' = [s \in Slots |-> IF s \in Z THEN "Z" ELSE hdr[s]]
    /\ tpc' = [tpc EXCEPT ![t] = "ret_push"]
    /\ UNCHANGED <<retTo, depth, nests, gets, q, held, cache, pending, inflight, cb, pb, ma, cm, dIn, dCa,
                   free, hwm, skind, srvIn, srvCa, stale, lateBad>>

(* ... then under memctx_Backend_lock onto the free lists of their kinds *)
RetPush(t) ==
    /\ tpc[t] = "ret_push"
    /\ free' = [k \in Kinds |-> free[k] \cup {r \in inflight[t] : r.k = k}]
    /\ inflight' = [inflight EXCEPT ![t] = {}]
    /\ tpc' = [tpc EXCEPT ![t] = retTo[t]]
    /\ UNCHANGED <<retTo, depth, nests, gets, q, held, cache, pending, cb, pb, ma, cm, dIn, dCa,
                   hwm, hdr, skind, srvIn, srvCa, stale, lateBad>>

(* the outermost execution's scope_exit, after memctx_delete (&exec_ctx) released every run:
   memctx_thread_trim () -- every pending run goes back ... *)
QueryEnd(t) ==
    /\ tpc[t] = "run"
    /\ depth[t] = 1
    /\ held[t] = {}
    /\ IF pending[t] /= {}
       THEN /\ inflight' = [inflight EXCEPT ![t] = pending[t]]
            /\ pending' = [pending EXCEPT ![t] = {}]
            /\ pb' = [pb EXCEPT ![t] = 0]
            /\ dCa' = [dCa EXCEPT ![t] = Acc(dCa[t], -pb[t])]
            /\ srvCa' = srvCa + Spill(dCa[t], -pb[t])
            /\ tpc' = [tpc EXCEPT ![t] = "ret_madv"]
            /\ retTo' = [retTo EXCEPT ![t] = "trim"]
       ELSE /\ tpc' = [tpc EXCEPT ![t] = "trim"]
            /\ UNCHANGED <<inflight, pending, pb, dCa, srvCa, retTo>>
    /\ UNCHANGED <<depth, nests, gets, q, held, cache, cb, ma, cm, dIn, free, hwm, hdr, skind, srvIn, stale, lateBad>>

(* ... then memctx_account_flush () *)
TrimFlush(t) ==
    /\ tpc[t] = "trim"
    /\ srvIn' = srvIn + dIn[t]
    /\ srvCa' = srvCa + dCa[t]
    /\ dIn' = [dIn EXCEPT ![t] = 0]
    /\ dCa' = [dCa EXCEPT ![t] = 0]
    /\ depth' = [depth EXCEPT ![t] = 0]
    /\ q' = [q EXCEPT ![t] = q[t] + 1]
    /\ tpc' = [tpc EXCEPT ![t] = "idle"]
    /\ UNCHANGED <<retTo, nests, gets, held, cache, pending, inflight, cb, pb, ma, cm, free, hwm, hdr, skind, stale, lateBad>>

(* db_private_free () of a value of a released ROW run: memctx_free () reads the kind at
   memctx_block_of (ptr) -- ROW: nothing; else memctx_free_general (): not GENERAL: nothing *)
LateFree(t, s) ==
    /\ tpc[t] = "run"
    /\ s \in stale
    /\ hdr[s] \notin {"R", "Z"}
    /\ lateBad' = TRUE
    /\ UNCHANGED <<tvars, free, hwm, hdr, skind, srvIn, srvCa, stale>>

Finish(t) ==
    /\ tpc[t] = "idle"
    /\ q[t] = Queries
    /\ tpc' = [tpc EXCEPT ![t] = "done"]
    /\ UNCHANGED <<retTo, depth, nests, gets, q, held, cache, pending, inflight, cb, pb, ma, cm, dIn, dCa, gvars>>

Done ==
    /\ \A t \in Threads : tpc[t] = "done"
    /\ UNCHANGED vars

Next ==
    \/ \E t \in Threads :
         \/ QueryBegin(t) \/ NestBegin(t) \/ NestEnd(t) \/ QueryEnd(t) \/ TrimFlush(t)
         \/ \E k \in Kinds, n \in Lens : GetLocal(t, k, n) \/ GetGlobal(t, k, n)
         \/ \E h \in held[t] : Put(t, h)
         \/ RetMadv(t) \/ RetPush(t) \/ Finish(t)
         \/ \E s \in Slots : LateFree(t, s)
    \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

-----------------------------------------------------------------------------
(* properties *)

LocRuns ==
    UNION {  {[w |-> "h", t |-> t, d |-> h.d, r |-> h.r] : h \in held[t]}
           \cup {[w |-> "c", t |-> t, d |-> 0, r |-> r] : r \in cache[t]}
           \cup {[w |-> "p", t |-> t, d |-> 0, r |-> r] : r \in pending[t]}
           \cup {[w |-> "i", t |-> t, d |-> 0, r |-> r] : r \in inflight[t]} : t \in Threads}
    \cup {[w |-> "f", t |-> "-", d |-> 0, r |-> r] : r \in free["R"] \cup free["G"]}

(* no run is in two places (two contexts, a context and a cache, a cache and the range ...):
   every slot handed out so far is in exactly one run in exactly one place *)
OnePlace ==
    /\ \A x, y \in LocRuns : x /= y => RunSlots(x.r) \cap RunSlots(y.r) = {}
    /\ UNION {RunSlots(x.r) : x \in LocRuns} = 0 .. (hwm - 1)

(* a run keeps its kind: in every list, cache and context, every slot of it has the kind it first served *)
KindKept ==
    /\ \A k \in Kinds : \A r \in free[k] : r.k = k
    /\ \A x \in LocRuns : \A s \in RunSlots(x.r) : skind[s] = x.r.k
KindNeverChanges == [][\A s \in Slots : skind[s] /= "none" => skind'[s] = skind[s]]_vars

(* a run held, kept or pending keeps its header; a run in the range has none (its pages went) *)
Headers ==
    /\ \A x \in LocRuns : x.w \in {"h", "c", "p"} => hdr[x.r.s] = x.r.k
    /\ \A k \in Kinds : \A r \in free[k] : \A s \in RunSlots(r) : hdr[s] = "Z"

(* the accounting: per context, per thread, the caches, the server totals within the batch *)
Accounting ==
    /\ \A t \in Threads :
         /\ ma[t] = SumN({h.r : h \in held[t]})
         /\ \A d \in Depths, k \in Kinds :
              cm[t][d][k] = SumN({h.r : h \in {x \in held[t] : x.d = d /\ x.r.k = k}})
         /\ cb[t] = SumN(cache[t])
         /\ pb[t] = SumN(pending[t])
         /\ -Batch < dIn[t] /\ dIn[t] < Batch
         /\ -Batch < dCa[t] /\ dCa[t] < Batch
    /\ srvIn + SumF(dIn, Threads) = SumF(ma, Threads)
    /\ srvCa + SumF(dCa, Threads) = SumF(cb, Threads) + SumF(pb, Threads)

(* the kept cache never passes its cap; pending never passes the flush mark *)
CacheBound == \A t \in Threads : cb[t] <= Cap /\ pb[t] <= FlushHi

(* between queries a thread holds nothing, has nothing pending or on its way back, and its
   deltas are in the server totals *)
IdleClean ==
    \A t \in Threads : tpc[t] \in {"idle", "done"} =>
        /\ held[t] = {} /\ pending[t] = {} /\ inflight[t] = {}
        /\ dIn[t] = 0 /\ dCa[t] = 0 /\ depth[t] = 0

(* every thread between queries: the server totals are exact *)
ServerExactWhenIdle ==
    (\A t \in Threads : tpc[t] \in {"idle", "done"}) =>
        /\ srvIn = SumF(ma, Threads)
        /\ srvCa = SumF(cb, Threads)

(* a late free of a ROW value never reads anything but a ROW header or zero: it never acts on a
   context -- of its own thread or of another (phase 1 isolation) *)
LateFreeSafe == ~lateBad

AllFinish == <>(\A t \in Threads : tpc[t] = "done")
=============================================================================
