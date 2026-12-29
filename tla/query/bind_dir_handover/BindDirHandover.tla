---------------------------- MODULE BindDirHandover ----------------------------
\* PR#9055 (CBRD-28654): the plan-variant directory (bind_dir) of a query's base XASL cache
\* entry is handed from the entry being recompiled (old) to its replacement (new), which keeps
\* the generation (time_stored).  Clients (xcache_bind_variant) look the base entry up by SHA-1,
\* lock its cache_clones_mutex, and use its directory, starting one when it has none.
\* FIX = FALSE models develop (no hand-over, no wait), FIX = TRUE the PR head 68b6f0042.
EXTENDS Naturals, FiniteSets

CONSTANTS Clients, Tries, FIX, InitDir   \* InitDir: 0 = old has no directory yet, 1 = it has dir 1

VARIABLES oldFlag,     \* "none" | "TBR" | "WAS"   (xasl_id.cache_flag of old)
          newIn,       \* new entry inserted in the hash (insert_given)
          newPending,  \* new->bind_dir_pending
          dirOld, dirNew, inFlight,  \* directory ids, 0 = NULL; inFlight = recompiler's local bind_dir
          rpc,         \* recompiler pc
          mutex,       \* {} or {<<entry, who>>}  -- one mutex per entry, modelled as a set of holders
          cpc, centry, ctries,
          nextId,      \* next fresh directory id a client would malloc
          created      \* ids of directories clients started

vars == <<oldFlag, newIn, newPending, dirOld, dirNew, inFlight, rpc, mutex, cpc, centry, ctries, nextId, created>>

Held(e) == \E h \in mutex : h[1] = e

Init == /\ oldFlag = "none" /\ newIn = FALSE /\ newPending = FALSE
        /\ dirOld = InitDir /\ dirNew = 0 /\ inFlight = 0
        /\ rpc = "r1" /\ mutex = {}
        /\ cpc = [c \in Clients |-> "find"] /\ centry = [c \in Clients |-> "none"]
        /\ ctries = [c \in Clients |-> 0]
        /\ nextId = 2 /\ created = {}

\* ---- recompiler (xcache_insert, recompile_xasl) ----
\* xasl_cache.c:2156-2158 CAS old -> TO_BE_RECOMPILED
R1 == /\ rpc = "r1" /\ oldFlag = "none" /\ oldFlag' = "TBR" /\ rpc' = "r2"
      /\ UNCHANGED <<newIn, newPending, dirOld, dirNew, inFlight, mutex, cpc, centry, ctries, nextId, created>>
\* :2009 bind_dir_pending = (to_be_recompiled != NULL) ; :2013 insert_given
R2 == /\ rpc = "r2" /\ newIn' = TRUE /\ newPending' = FIX /\ rpc' = IF FIX THEN "r3" ELSE "r5"
      /\ UNCHANGED <<oldFlag, dirOld, dirNew, inFlight, mutex, cpc, centry, ctries, nextId, created>>
\* :2074-2077 under old's mutex: take old->bind_dir
R3 == /\ rpc = "r3" /\ ~Held("old") /\ inFlight' = dirOld /\ dirOld' = 0 /\ rpc' = "r4"
      /\ UNCHANGED <<oldFlag, newIn, newPending, dirNew, mutex, cpc, centry, ctries, nextId, created>>
\* :2079-2083 under new's mutex: new->bind_dir = it, pending = false
R4 == /\ rpc = "r4" /\ ~Held("new") /\ dirNew' = inFlight /\ inFlight' = 0 /\ newPending' = FALSE /\ rpc' = "r5"
      /\ UNCHANGED <<oldFlag, newIn, dirOld, mutex, cpc, centry, ctries, nextId, created>>
\* :2086-2105 CAS old -> WAS_RECOMPILED
R5 == /\ rpc = "r5" /\ oldFlag' = "WAS" /\ rpc' = "done"
      /\ UNCHANGED <<newIn, newPending, dirOld, dirNew, inFlight, mutex, cpc, centry, ctries, nextId, created>>

\* ---- client (xcache_bind_variant) ----
\* :3346 xcache_find_sha1: compare_key skips WAS_RECOMPILED (:1002) and, for a lookup without
\* SKIP_TO_BE_RECOMPILED, may return either entry while both are in the hash.
Findable == {e \in {"old", "new"} : (e = "old" /\ oldFlag # "WAS") \/ (e = "new" /\ newIn)}
CFind(c) == /\ cpc[c] = "find" /\ Findable # {}
            /\ \E e \in Findable : centry' = [centry EXCEPT ![c] = e]
            /\ cpc' = [cpc EXCEPT ![c] = "lock"]
            /\ UNCHANGED <<oldFlag, newIn, newPending, dirOld, dirNew, inFlight, rpc, mutex, ctries, nextId, created>>
\* :3362-3367 lock, check pending / recompile flags (fixed entry stays valid even if WAS meanwhile)
Busy(e) == IF e = "old" THEN oldFlag # "none" ELSE newPending
CLock(c) == /\ cpc[c] = "lock" /\ ~Held(centry[c])
            /\ IF FIX /\ Busy(centry[c])
               THEN /\ ctries' = [ctries EXCEPT ![c] = @ + 1]
                    /\ cpc' = [cpc EXCEPT ![c] = IF ctries[c] + 1 > Tries THEN "notfound" ELSE "find"]
                    /\ UNCHANGED mutex
               ELSE /\ mutex' = mutex \cup {<<centry[c], c>>} /\ cpc' = [cpc EXCEPT ![c] = "use"]
                    /\ UNCHANGED ctries
            /\ UNCHANGED <<oldFlag, newIn, newPending, dirOld, dirNew, inFlight, rpc, centry, nextId, created>>
\* :3383-3400 use the entry's directory, malloc one when it has none; :3512 unlock
CUse(c) == /\ cpc[c] = "use"
           /\ LET e == centry[c] IN
              IF (e = "old" /\ dirOld = 0) \/ (e = "new" /\ dirNew = 0)
              THEN /\ dirOld' = IF e = "old" THEN nextId ELSE dirOld
                   /\ dirNew' = IF e = "new" THEN nextId ELSE dirNew
                   /\ created' = created \cup {nextId} /\ nextId' = nextId + 1
              ELSE UNCHANGED <<dirOld, dirNew, created, nextId>>
           /\ mutex' = {h \in mutex : h[2] # c} /\ cpc' = [cpc EXCEPT ![c] = "done"]
           /\ UNCHANGED <<oldFlag, newIn, newPending, inFlight, rpc, centry, ctries>>

Next == \/ R1 \/ R2 \/ R3 \/ R4 \/ R5
        \/ \E c \in Clients : CFind(c) \/ CLock(c) \/ CUse(c)
        \/ (rpc = "done" /\ \A c \in Clients : cpc[c] \in {"done", "notfound"} /\ UNCHANGED vars)

Spec == Init /\ [][Next]_vars

\* The generation has one directory at a time: a client never starts a second one while one
\* exists on either entry or is being handed over (that second one hands out #0, #1 again).
OneDir == Cardinality({d \in {dirOld, dirNew, inFlight} : d # 0}) <= 1
\* A directory, once there, is never lost: when the recompile is done the new entry holds the
\* first directory of the generation (the old entry's, or the first a client started).
FirstDir == IF InitDir = 1 THEN 1 ELSE IF created = {} THEN 0 ELSE 2
Kept == rpc = "done" => (dirNew = FirstDir /\ dirOld = 0)
Safe == OneDir /\ Kept
=============================================================================
