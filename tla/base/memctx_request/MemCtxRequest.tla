---------------------------- MODULE MemCtxRequest ----------------------------
(***************************************************************************)
(* CBRD-28848 phase 3: the request context (memory_context.c).             *)
(*                                                                         *)
(* One thread entry's request context (its owner thread Owner), seen by    *)
(* every thread that may free one of its pointers.  A bracket (a request,  *)
(* a parallel task, SA's outermost enter_server) is counted by depth; the  *)
(* outermost end resets the context: a new epoch, every chunk released,    *)
(* the carve position back to the start of its first block (the keeper).   *)
(* A chunk's header holds the epoch it was carved in.  Code holds pointers *)
(* (held) and may free them on any thread, at any time -- after the       *)
(* request ended (late) or on another thread (foreign): both are bugs the  *)
(* contract forbids, which the checks must make harmless.                  *)
(*                                                                         *)
(*   CheckEpoch      memctx_free_checked (): the chunk's epoch = ctx epoch  *)
(*   CheckOwner      memctx_free_checked (): ctx->ts = the freeing thread   *)
(*   DepthCounted    memctx_request_begin/end count a depth; FALSE = the    *)
(*                   bracket follows db_on_server, which SA's method call   *)
(*                   (EXIT_SERVER_IN_METHOD_CALL) drops to 0 mid-request,   *)
(*                   so the method's own exit looks outermost              *)
(*   ReleaseOnRetire memctx_thread_release () in retire_context ()          *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Threads, Owner, NAddrs, MaxEpoch, MaxDepth, MaxHeld,
          CheckEpoch, CheckOwner, DepthCounted, ReleaseOnRetire

Addrs == 1..NAddrs

VARIABLES
  depth,      \* the owner's open brackets
  epoch,      \* the request context's epoch
  outerEpoch, \* the epoch when the outermost bracket opened
  hdr,        \* hdr[a]: the epoch in the chunk header at a (0: never carved)
  st,         \* st[a] \in {"none", "live", "free"} ("free": on the free list)
  bump,       \* the next carve position
  held,       \* pointers code holds: [a |-> address, e |-> epoch it was handed out in]
  corrupt,    \* ghost: an accepted free put a chunk on the free list that was not the freeing holder's live chunk
  cause,      \* ghost: why ("none", "foreign", "late", "recarved")
  cached,     \* runs the owner's thread cache keeps (0..2)
  hasCtx,     \* the entry has a request context
  retired     \* the entry is back in its pool

vars == <<depth, epoch, outerEpoch, hdr, st, bump, held, corrupt, cause, cached, hasCtx, retired>>

Init ==
  /\ depth = 0 /\ epoch = 1 /\ outerEpoch = 1
  /\ hdr = [a \in Addrs |-> 0] /\ st = [a \in Addrs |-> "none"] /\ bump = 1
  /\ held = {} /\ corrupt = FALSE /\ cause = "none"
  /\ cached = 0 /\ hasCtx = FALSE /\ retired = FALSE

(* memctx_request_begin (): the outermost begin makes (or takes) the request context *)
Begin ==
  /\ ~retired /\ depth < MaxDepth
  /\ depth' = depth + 1
  /\ hasCtx' = TRUE
  /\ outerEpoch' = IF depth = 0 THEN epoch ELSE outerEpoch
  /\ UNCHANGED <<epoch, hdr, st, bump, held, corrupt, cause, cached, retired>>

(* memctx_reset () of the request context: epoch + 1, every chunk released, blocks but the keeper to the cache *)
Reset ==
  /\ epoch' = epoch + 1
  /\ st' = [a \in Addrs |-> "none"]
  /\ bump' = 1
  /\ cached' = IF cached < 2 THEN cached + 1 ELSE 2

(* memctx_request_end (): only the outermost end resets -- or, not counted, any end *)
End ==
  /\ depth > 0 /\ epoch < MaxEpoch
  /\ depth' = depth - 1
  /\ IF DepthCounted
       THEN IF depth = 1 THEN Reset ELSE UNCHANGED <<epoch, st, bump, cached>>
       ELSE Reset
  /\ UNCHANGED <<outerEpoch, hdr, held, corrupt, cause, hasCtx, retired>>

(* db_private_alloc () on the owner inside a bracket: a free chunk, else a fresh carve *)
AllocFree(a) ==
  /\ depth > 0 /\ hasCtx /\ Cardinality (held) < MaxHeld
  /\ st[a] = "free"
  /\ st' = [st EXCEPT ![a] = "live"]
  /\ held' = held \cup {[a |-> a, e |-> epoch]}
  /\ UNCHANGED <<depth, epoch, outerEpoch, hdr, bump, corrupt, cause, cached, hasCtx, retired>>

AllocCarve ==
  /\ depth > 0 /\ hasCtx /\ Cardinality (held) < MaxHeld
  /\ bump <= NAddrs
  /\ hdr' = [hdr EXCEPT ![bump] = epoch]
  /\ st' = [st EXCEPT ![bump] = "live"]
  /\ held' = held \cup {[a |-> bump, e |-> epoch]}
  /\ bump' = bump + 1
  /\ UNCHANGED <<depth, epoch, outerEpoch, corrupt, cause, cached, hasCtx, retired>>

(* db_private_free () of a held pointer on thread t, at any time.  Without a free (hasCtx FALSE: the entry gave its
   request context back) the block's owner is NULL: refused whatever the checks, so the action is not taken *)
Free(t, p) ==
  LET ownerOk == ~CheckOwner \/ t = Owner
      epochOk == ~CheckEpoch \/ hdr[p.a] = epoch
      legit   == t = Owner /\ p.e = epoch /\ st[p.a] = "live"
      why     == IF t # Owner THEN "foreign"
                 ELSE IF p.e # epoch /\ hdr[p.a] = epoch THEN "recarved"
                 ELSE "late"
  IN /\ p \in held /\ hasCtx
     /\ held' = held \ {p}
     \* every modeled address lies in the request context's first block, which its reset keeps (owner set):
     \* only the checks refuse a free there
     /\ IF ownerOk /\ epochOk
          THEN /\ st' = [st EXCEPT ![p.a] = "free"]
               /\ corrupt' = (corrupt \/ ~legit)
               /\ cause' = IF ~legit /\ cause = "none" THEN why ELSE cause
          ELSE UNCHANGED <<st, corrupt, cause>>          \* refused: nothing done, counted
     /\ UNCHANGED <<depth, epoch, outerEpoch, hdr, bump, cached, hasCtx, retired>>

(* entry_manager::retire_context (): the entry goes back to its pool idle *)
Retire ==
  /\ ~retired /\ depth = 0
  /\ retired' = TRUE
  /\ IF ReleaseOnRetire
       THEN /\ cached' = 0 /\ hasCtx' = FALSE
            /\ st' = [a \in Addrs |-> "none"] /\ bump' = 1
            /\ epoch' = IF epoch < MaxEpoch THEN epoch + 1 ELSE epoch
       ELSE UNCHANGED <<cached, hasCtx, st, bump, epoch>>
  /\ UNCHANGED <<depth, outerEpoch, hdr, held, corrupt, cause>>

(* another OS thread claims the entry: it starts from what the entry kept *)
Claim ==
  /\ retired
  /\ retired' = FALSE
  /\ UNCHANGED <<depth, epoch, outerEpoch, hdr, st, bump, held, corrupt, cause, cached, hasCtx>>

Next ==
  \/ Begin \/ End \/ AllocCarve \/ Retire \/ Claim
  \/ \E a \in Addrs : AllocFree(a)
  \/ \E t \in Threads, p \in held : Free(t, p)

Spec == Init /\ [][Next]_vars

(* no free of another thread is ever accepted (J2) *)
NoForeignCorruption == cause # "foreign"
(* a late free is accepted only where the address was carved again in the current epoch (J3, and its limit) *)
NoLateCorruptionUnlessRecarved == corrupt => cause \in {"recarved", "foreign"}
(* nothing corrupts at all: fails even with the checks -- an address carved again cannot be told apart *)
NoCorruption == ~corrupt
(* while the outermost bracket is open, its request's memory is not reset (SA's method call) *)
OuterSafe == depth > 0 => epoch = outerEpoch
(* a retired entry keeps no request context and no cached run (J4) *)
RetireEmpty == retired => (cached = 0 /\ ~hasCtx)

TypeOK ==
  /\ depth \in 0..MaxDepth /\ epoch \in 1..MaxEpoch
  /\ st \in [Addrs -> {"none", "live", "free"}]
  /\ cause \in {"none", "foreign", "late", "recarved"}
=============================================================================
