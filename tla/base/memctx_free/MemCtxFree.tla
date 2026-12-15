----------------------------- MODULE MemCtxFree -----------------------------
(* CBRD-28848, PR #9229 review: what db_private_free () of a context's address reads before it acts.

   before = 09b45889b: memctx_free_checked () reads the block header at the start of the address's
   slot (kind, owner) and then the owner context (ctx->ts, ctx->epoch).
   after  = 54cf293bd: it asks a table outside the range first (a byte per slot: MEMCTX_SLOT_HEAD
   while the slot starts a run a thread holds), then one word of the header (owner_ts, compared by
   value), and goes on only in a block that names the calling thread.

   Only GENERAL runs are modelled: ROW runs are never merged, and a free of a ROW slot's address
   does nothing once the table says ROW.  A run is [s, n]; its header is in its first slot. *)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Threads,
    NSlots,     \* slots in the range
    Lens,       \* run lengths asked for
    Cap,        \* runs a thread keeps in its cache
    MaxGets,    \* runs a thread takes at most
    FIX,        \* "before" | "after"
    ATOMIC      \* after: the table load and the header read are one step (not what the code does)

ASSUME FIX \in {"before", "after"} /\ ATOMIC \in BOOLEAN

Slots == 0 .. (NSlots - 1)
Run(s, n) == [s |-> s, n |-> n]
RunSlots(r) == r.s .. (r.s + r.n - 1)
NoSlot == NSlots

(* memctx_coalesce (): adjacent free runs become one *)
RECURSIVE Merge(_)
Merge(F) ==
    IF \E a, b \in F : a.s + a.n = b.s
    THEN LET p == CHOOSE p \in F \X F : p[1].s + p[1].n = p[2].s
         IN Merge((F \ {p[1], p[2]}) \cup {Run(p[1].s, p[1].n + p[2].n)})
    ELSE F

VARIABLES
    free,     \* the range's free runs (pages gone)
    hwm,      \* fresh slots start here
    held,     \* thread -> runs its contexts hold
    cache,    \* thread -> runs it keeps (header kept, no context)
    ret,      \* thread -> runs on their way back to the range (memctx_return_runs ())
    rpc,      \* thread -> "none" | "unhead" | "madv" | "push"
    gets,     \* thread -> runs taken so far
    hdr,      \* slot -> "Z" zero pages | "H" a block header | "D" a value's bytes
    own,      \* slot -> the thread its header names (owner_ts), "nil" for none
    head,     \* slot -> MEMCTX_SLOT_HEAD in the slot states
    stale,    \* start slots of runs a context let go: a chunk of them may still be freed
    fl,       \* thread -> the slot of the free it is in the middle of (NoSlot: none)
    badHdr,   \* a free took a value's bytes for a block header and went on to its context
    badCtx,   \* a free read a context of another thread
    wordD     \* after: the one word a free compares was a value's bytes

vars == <<free, hwm, held, cache, ret, rpc, gets, hdr, own, head, stale, fl, badHdr, badCtx, wordD>>

Init ==
    /\ free = {} /\ hwm = 0
    /\ held = [t \in Threads |-> {}] /\ cache = [t \in Threads |-> {}] /\ ret = [t \in Threads |-> {}]
    /\ rpc = [t \in Threads |-> "none"] /\ gets = [t \in Threads |-> 0]
    /\ hdr = [s \in Slots |-> "Z"] /\ own = [s \in Slots |-> "nil"] /\ head = [s \in Slots |-> FALSE]
    /\ stale = {} /\ fl = [t \in Threads |-> NoSlot]
    /\ badHdr = FALSE /\ badCtx = FALSE /\ wordD = FALSE

Busy(t) == rpc[t] /= "none" \/ fl[t] /= NoSlot

(* memctx_block_attach (): the header is written, the thread last; the rest of the run is the context's to fill *)
Install(t, b) ==
    /\ hdr' = [s \in Slots |-> IF s = b.s THEN "H" ELSE IF s \in RunSlots(b) THEN "D" ELSE hdr[s]]
    /\ own' = [own EXCEPT ![b.s] = t]
    /\ held' = [held EXCEPT ![t] = held[t] \cup {b}]
    /\ gets' = [gets EXCEPT ![t] = gets[t] + 1]

(* memctx_block_get () from the thread's cache: exact length, the slot states untouched *)
GetLocal(t, n) ==
    /\ ~Busy(t) /\ gets[t] < MaxGets
    /\ \E r \in cache[t] :
         /\ r.n = n
         /\ cache' = [cache EXCEPT ![t] = cache[t] \ {r}]
         /\ Install(t, r)
    /\ UNCHANGED <<free, hwm, ret, rpc, head, stale, fl, badHdr, badCtx, wordD>>

(* memctx_global_get () under the range's lock, then the header, then MEMCTX_SLOT_HEAD *)
GetGlobal(t, n) ==
    /\ ~Busy(t) /\ gets[t] < MaxGets
    /\ ~\E r \in cache[t] : r.n = n
    /\ LET Fit(F) == {r \in F : r.n >= n}
           Best(F) == {r \in Fit(F) : \A x \in Fit(F) : r.n <= x.n}
           merged == Merge(free)
           Take(F, r) == /\ free' = (F \ {r}) \cup (IF r.n > n THEN {Run(r.s + n, r.n - n)} ELSE {})
                         /\ Install(t, Run(r.s, n))
                         /\ head' = [head EXCEPT ![r.s] = TRUE]
                         /\ hwm' = hwm
       IN
       \/ /\ Fit(free) /= {}
          /\ \E r \in Best(free) : Take(free, r)
       \/ /\ Fit(free) = {} /\ hwm + n <= NSlots
          /\ Install(t, Run(hwm, n))
          /\ head' = [head EXCEPT ![hwm] = TRUE]
          /\ hwm' = hwm + n /\ free' = free
       \/ /\ Fit(free) = {} /\ hwm + n > NSlots /\ Fit(merged) /= {}
          /\ \E r \in Best(merged) : Take(merged, r)
    /\ UNCHANGED <<cache, ret, rpc, stale, fl, badHdr, badCtx, wordD>>

(* memctx_block_put (): no context holds the run; kept, or on its way back *)
Put(t, r) ==
    /\ ~Busy(t) /\ r \in held[t]
    /\ held' = [held EXCEPT ![t] = held[t] \ {r}]
    /\ own' = [own EXCEPT ![r.s] = "nil"]
    /\ stale' = stale \cup {r.s}
    /\ IF Cardinality(cache[t]) < Cap
       THEN /\ cache' = [cache EXCEPT ![t] = cache[t] \cup {r}]
            /\ UNCHANGED <<ret, rpc>>
       ELSE /\ ret' = [ret EXCEPT ![t] = {r}]
            /\ rpc' = [rpc EXCEPT ![t] = "unhead"]
            /\ UNCHANGED cache
    /\ UNCHANGED <<free, hwm, gets, hdr, head, fl, badHdr, badCtx, wordD>>

(* memctx_thread_trim (): the kept runs go back too *)
Trim(t) ==
    /\ ~Busy(t) /\ cache[t] /= {}
    /\ ret' = [ret EXCEPT ![t] = cache[t]]
    /\ cache' = [cache EXCEPT ![t] = {}]
    /\ rpc' = [rpc EXCEPT ![t] = "unhead"]
    /\ UNCHANGED <<free, hwm, held, gets, hdr, own, head, stale, fl, badHdr, badCtx, wordD>>

(* memctx_return_runs (): the first slot stops being a head (after only), the pages go, the range takes the run *)
RetUnhead(t) ==
    /\ rpc[t] = "unhead"
    /\ head' = IF FIX = "after" THEN [s \in Slots |-> IF \E r \in ret[t] : r.s = s THEN FALSE ELSE head[s]] ELSE head
    /\ rpc' = [rpc EXCEPT ![t] = "madv"]
    /\ UNCHANGED <<free, hwm, held, cache, ret, gets, hdr, own, stale, fl, badHdr, badCtx, wordD>>

RetMadv(t) ==
    /\ rpc[t] = "madv"
    /\ LET Z == UNION {RunSlots(r) : r \in ret[t]}
       IN /\ hdr' = [s \in Slots |-> IF s \in Z THEN "Z" ELSE hdr[s]]
          /\ own' = [s \in Slots |-> IF s \in Z THEN "nil" ELSE own[s]]
    /\ rpc' = [rpc EXCEPT ![t] = "push"]
    /\ UNCHANGED <<free, hwm, held, cache, ret, gets, head, stale, fl, badHdr, badCtx, wordD>>

RetPush(t) ==
    /\ rpc[t] = "push"
    /\ free' = free \cup ret[t]
    /\ ret' = [ret EXCEPT ![t] = {}]
    /\ rpc' = [rpc EXCEPT ![t] = "none"]
    /\ UNCHANGED <<hwm, held, cache, gets, hdr, own, head, stale, fl, badHdr, badCtx, wordD>>

(* before: memctx_free_checked () reads blk->kind and blk->owner at the slot's start, then ctx->ts.
   One step is enough to show what it can read. *)
FreeBefore(t, s) ==
    /\ FIX = "before" /\ ~Busy(t) /\ s \in stale
    /\ \/ /\ hdr[s] = "D" /\ badHdr' = TRUE /\ UNCHANGED badCtx
       \/ /\ hdr[s] = "H" /\ own[s] \notin {"nil", t} /\ badCtx' = TRUE /\ UNCHANGED badHdr
    /\ UNCHANGED <<free, hwm, held, cache, ret, rpc, gets, hdr, own, head, stale, fl, wordD>>

(* after: memctx_ptr_slot () -- only a slot that is a head is read at all *)
FreeLoad(t, s) ==
    /\ FIX = "after" /\ ~ATOMIC /\ ~Busy(t) /\ s \in stale
    /\ head[s]
    /\ fl' = [fl EXCEPT ![t] = s]
    /\ UNCHANGED <<free, hwm, held, cache, ret, rpc, gets, hdr, own, head, stale, badHdr, badCtx, wordD>>

(* ... then memctx_block_thread (): one word, compared with the thread's own state; "H" naming the
   thread goes on to the block (its own), anything else is refused *)
FreeRead(t) ==
    /\ fl[t] /= NoSlot
    /\ wordD' = (wordD \/ hdr[fl[t]] = "D")
    /\ fl' = [fl EXCEPT ![t] = NoSlot]
    /\ UNCHANGED <<free, hwm, held, cache, ret, rpc, gets, hdr, own, head, stale, badHdr, badCtx>>

FreeAtomic(t, s) ==
    /\ FIX = "after" /\ ATOMIC /\ ~Busy(t) /\ s \in stale
    /\ head[s] /\ hdr[s] = "D"
    /\ wordD' = TRUE
    /\ UNCHANGED <<free, hwm, held, cache, ret, rpc, gets, hdr, own, head, stale, fl, badHdr, badCtx>>

Next ==
    \/ \E t \in Threads :
         \/ \E n \in Lens : GetLocal(t, n) \/ GetGlobal(t, n)
         \/ \E r \in held[t] : Put(t, r)
         \/ Trim(t) \/ RetUnhead(t) \/ RetMadv(t) \/ RetPush(t)
         \/ \E s \in Slots : FreeBefore(t, s) \/ FreeLoad(t, s) \/ FreeAtomic(t, s)
         \/ FreeRead(t)
    \/ UNCHANGED vars

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
Places == UNION {held[t] \cup cache[t] \cup ret[t] : t \in Threads} \cup free

OnePlace ==
    /\ \A x, y \in Places : x /= y => RunSlots(x) \cap RunSlots(y) = {}
    /\ UNION {RunSlots(x) : x \in Places} = 0 .. (hwm - 1)

(* after: a slot the table calls a head holds a block header -- never a value's bytes, never zero pages *)
HeadIsHeader == FIX = "after" => \A s \in Slots : head[s] => hdr[s] = "H"

(* after: every run a thread holds or keeps starts at a head; no slot of a free run is one *)
HeadsAreRuns ==
    FIX = "after" =>
        /\ \A t \in Threads : \A r \in held[t] \cup cache[t] : head[r.s]
        /\ \A r \in free : \A s \in RunSlots(r) : ~head[s]

(* a header that names a thread is a run that thread's contexts hold *)
OwnerHolds == \A s \in Slots : (hdr[s] = "H" /\ own[s] /= "nil") => \E r \in held[own[s]] : r.s = s

NoBadHdr == ~badHdr
NoBadCtx == ~badCtx
NoWordD == ~wordD
=============================================================================
