-------------------------- MODULE LockHolderList --------------------------
(***************************************************************************)
(* CBRD-29239: the holder list of one lock resource without walks.        *)
(* A step is one section under res_mutex, or a step of a thread outside   *)
(* it (the look into the hold list of its transaction, a timeout, waking  *)
(* up).  README.md maps every action to the code.                         *)
(*                                                                        *)
(* VARIANT "develop" walks the list everywhere.                           *)
(*         "pr"      the change: the acquisition skips the walk only for  *)
(*                   a transaction whose threads cannot be two, and the   *)
(*                   grant of a blocked holder counts every other holder. *)
(*         "first"   the first version: it always skips that walk.        *)
(*         "wide"    "pr" with the shortcuts for every mode, not only for *)
(*                   SCH_S, IS and IX.                                    *)
(*         "noprev"  "pr" that forgets to set holder_prev of the          *)
(*                   neighbour when it links an entry.                    *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, LockTables

CONSTANTS
    VARIANT,
    NTHREADS,    \* threads
    SHARED,      \* threads 1..SHARED are of transaction 1, every other one has its own
    TURNS,       \* TRUE: threads of a transaction take turns (lock_group), FALSE: they do not (system transaction)
    EXCLUDE,     \* TRUE: no guest for the resource that the sleeping owner waits for (the code)
    MODES        \* lock modes that are requested

NONE == 0
NULLM == 2
IXM == 6
XM == 9
Threads == 1..NTHREADS
Entries == 1..(NTHREADS + 1)
TranOf(t) == IF t <= SHARED THEN 1 ELSE t
Trans == {TranOf(t) : t \in Threads}
Conv(r, c) == ConvT[r + 1][c + 1]
Comp(r, c) == CompT[r + 1][c + 1]
Weak(m) == IF VARIANT = "wide" THEN m > NULLM ELSE m \in {3, 4, 6}
Fast == VARIANT # "develop"

VARIABLE s     \* the resource, its entries and the threads, as one record

RECURSIVE ListFrom(_, _, _)
ListFrom(S, e, n) == IF e = NONE \/ n = 0 THEN <<>> ELSE <<e>> \o ListFrom(S, S.nxt[e], n - 1)
HL(S) == ListFrom(S, S.head, NTHREADS + 2)
RECURSIVE FoldG(_, _, _, _)            \* granted modes of the list l without entry x
FoldG(S, l, x, m) == IF l = <<>> THEN m ELSE FoldG(S, Tail(l), x, IF Head(l) = x THEN m ELSE Conv(S.g[Head(l)], m))
RECURSIVE FoldGB(_, _, _)              \* granted and blocked modes: total_holders_mode
FoldGB(S, l, m) == IF l = <<>> THEN m ELSE FoldGB(S, Tail(l), Conv(S.b[Head(l)], Conv(S.g[Head(l)], m)))
RECURSIVE FoldStop(_, _, _, _)         \* the same, but it stops at the mode stop
FoldStop(S, l, m, stop) == IF l = <<>> \/ m = stop THEN m ELSE FoldStop(S, Tail(l), Conv(S.b[Head(l)], Conv(S.g[Head(l)], m)), stop)
RECURSIVE FoldW(_, _, _)
FoldW(S, l, m) == IF l = <<>> THEN m ELSE FoldW(S, Tail(l), Conv(S.b[Head(l)], m))

(* lock_link_holder_after (), lock_unlink_holder () *)
Link(S, p, e) ==
    LET n == IF p = NONE THEN S.head ELSE S.nxt[p]
        A == [S EXCEPT !.prv[e] = p, !.nxt[e] = n]
        B == IF n = NONE \/ VARIANT = "noprev" THEN A ELSE [A EXCEPT !.prv[n] = e]
    IN  IF p = NONE THEN [B EXCEPT !.head = e] ELSE [B EXCEPT !.nxt[p] = e]
Unlink(S, e) ==
    LET p == S.prv[e]  n == S.nxt[e]
        A == IF p = NONE THEN [S EXCEPT !.head = n] ELSE [S EXCEPT !.nxt[p] = n]
        B == IF n = NONE THEN A ELSE [A EXCEPT !.prv[n] = p]
    IN  [B EXCEPT !.prv[e] = NONE, !.nxt[e] = NONE]
IsLinked(S, e) == IF S.prv[e] # NONE THEN S.nxt[S.prv[e]] = e ELSE S.head = e

(* lock_position_holder_entry () *)
FirstIdx(l, P(_)) == IF \E i \in 1..Len(l) : P(l[i]) THEN CHOOSE i \in 1..Len(l) : P(l[i]) /\ \A j \in 1..(i - 1) : ~P(l[j]) ELSE 0
Before(l, i) == IF i <= 1 THEN NONE ELSE l[i - 1]
Position(S, e) ==
    LET l == HL(S)
        free == FirstIdx(l, LAMBDA x : S.b[x] = NULLM)
        ta == FirstIdx(l, LAMBDA x : S.b[x] # NULLM /\ Comp(S.b[e], S.b[x]))
        tb == FirstIdx(l, LAMBDA x : S.b[x] # NULLM /\ Comp(S.b[e], S.g[x]) /\ ~Comp(S.b[x], S.g[e]))
        last == IF l = <<>> THEN NONE ELSE l[Len(l)]
        p == IF S.b[e] = NULLM THEN (IF free = 0 THEN last ELSE Before(l, free))
             ELSE IF ta # 0 THEN Before(l, ta)
             ELSE IF tb # 0 /\ (ta = 0 \/ tb < ta) THEN Before(l, tb)
             ELSE IF free # 0 THEN Before(l, free) ELSE last
    IN  Link(S, p, e)

Asleep(S, e) == S.pc[S.thr[e]] = "wait" /\ ~S.granted[S.thr[e]]

(* lock_grant_blocked_holder () *)
RECURSIVE BlockedRunEnd(_, _)
BlockedRunEnd(S, e) == IF S.nxt[e] # NONE /\ S.b[S.nxt[e]] # NULLM THEN BlockedRunEnd(S, S.nxt[e]) ELSE e
RECURSIVE GrantHolders(_, _, _)
GrantHolders(S, ph, n) ==
    LET h == IF ph = NONE THEN S.head ELSE S.nxt[ph] IN
    IF n = 0 \/ h = NONE \/ S.b[h] = NULLM THEN S
    ELSE LET mode == IF Fast THEN FoldG(S, HL(S), h, NULLM)                             \* every other holder
                     ELSE FoldG(S, ListFrom(S, S.nxt[h], NTHREADS + 2), NONE, NULLM) IN \* only those after it
         IF ~Comp(S.b[h], mode) THEN S
         ELSE IF ~Asleep(S, h) THEN GrantHolders(S, h, n - 1)
         ELSE LET q == BlockedRunEnd(S, h)
                  A == IF q = h THEN S ELSE Link(Unlink(S, h), q, h)
                  B == [A EXCEPT !.g[h] = S.b[h], !.b[h] = NULLM, !.granted[S.thr[h]] = TRUE]
              IN  GrantHolders(B, ph, n - 1)

(* a waiter becomes a holder: the common part of lock_grant_blocked_waiter () and _partial () *)
Without(l, i) == SubSeq(l, 1, i - 1) \o SubSeq(l, i + 1, Len(l))
GrantWaiterAt(S, i) ==
    LET e == S.wl[i]  m == S.b[e]
        A == [S EXCEPT !.wl = Without(S.wl, i), !.g[e] = m, !.b[e] = NULLM]
        B == Position(A, e)
    IN  [B EXCEPT !.tot = Conv(m, S.tot), !.held[TranOf(S.thr[e])] = @ \cup {e}, !.granted[S.thr[e]] = TRUE]
RECURSIVE GrantWaiters(_, _, _)
GrantWaiters(S, i, any) ==
    IF i > Len(S.wl) \/ ~Comp(S.b[S.wl[i]], S.tot)
    THEN IF any THEN [S EXCEPT !.twm = FoldW(S, S.wl, NULLM)] ELSE S
    ELSE IF Asleep(S, S.wl[i]) THEN GrantWaiters(GrantWaiterAt(S, i), i, TRUE) ELSE GrantWaiters(S, i + 1, any)
RECURSIVE GrantPartial(_, _, _)
GrantPartial(S, i, mode) ==
    IF i > Len(S.wl) THEN [S EXCEPT !.twm = mode]
    ELSE LET e == S.wl[i] IN
         IF ~Comp(S.b[e], mode) THEN [S EXCEPT !.twm = FoldW(S, SubSeq(S.wl, i, Len(S.wl)), mode)]
         ELSE IF Comp(S.b[e], S.tot) /\ Asleep(S, e) THEN GrantPartial(GrantWaiterAt(S, i), i, mode)
         ELSE GrantPartial(S, i + 1, Conv(S.b[e], mode))

(* total_holders_mode after an entry has left (left = its mode) or has given up its conversion (left = 0) *)
Retotal(S, left) ==
    LET full == FoldGB(S, HL(S), NULLM)
        t == IF ~Fast THEN full
             ELSE IF S.head = NONE THEN NULLM
             ELSE IF ~Weak(S.tot) THEN full
             ELSE IF left = 0 \/ left = S.tot THEN FoldStop(S, HL(S), NULLM, S.tot)
             ELSE S.tot
    IN  [S EXCEPT !.tot = t, !.same = @ /\ t = full, !.short = @ \/ (Fast /\ Weak(S.tot))]
AfterLeave(S) == IF S.head = NONE /\ S.wl = <<>> THEN S ELSE GrantWaiters(GrantHolders(S, NONE, NTHREADS + 2), 1, FALSE)

---------------------------------------------------------------------------
Init == s = [head |-> NONE, nxt |-> [e \in Entries |-> NONE], prv |-> [e \in Entries |-> NONE],
             g |-> [e \in Entries |-> NULLM], b |-> [e \in Entries |-> NULLM], thr |-> [e \in Entries |-> 1],
             tot |-> NULLM, twm |-> NULLM, wl |-> <<>>, held |-> [x \in Trans |-> {}],
             pc |-> [t \in Threads |-> "idle"], want |-> [t \in Threads |-> NULLM], found |-> [t \in Threads |-> NONE],
             granted |-> [t \in Threads |-> FALSE], same |-> TRUE, short |-> FALSE]

InList(S) == {HL(S)[i] : i \in 1..Len(HL(S))}
OnQueue(S) == {S.wl[i] : i \in 1..Len(S.wl)}
Free(S) == Entries \ (InList(S) \cup OnQueue(S) \cup UNION {S.held[x] : x \in Trans})
MyWait(S, t) == {e \in OnQueue(S) : TranOf(S.thr[e]) = TranOf(t)}
Siblings(t) == {u \in Threads \ {t} : TranOf(u) = TranOf(t)}
(* lock_group::enter (): alone, or the guest of an owner that sleeps for another resource *)
MayEnter(t) == TURNS => \A u \in Siblings(t) : s.pc[u] = "idle" \/ (~EXCLUDE /\ s.pc[u] = "wait")
Alone(t) == Siblings(t) = {}           \* tran_index > LOG_SYSTEM_TRAN_INDEX and not gated

Look(t) == /\ s.pc[t] = "idle" /\ MayEnter(t)
           /\ \E m \in MODES : s' = [s EXCEPT !.pc[t] = "looked", !.want[t] = m,
                    !.found[t] = IF s.held[TranOf(t)] = {} THEN NONE ELSE CHOOSE e \in s.held[TranOf(t)] : TRUE]

Rest(S, t) == [S EXCEPT !.pc[t] = "idle", !.want[t] = NULLM, !.found[t] = NONE, !.granted[t] = FALSE]

NewRequester(t) ==
    LET m == s.want[t]  e == CHOOSE x \in Free(s) : TRUE
        A == [s EXCEPT !.g[e] = m, !.b[e] = NULLM, !.thr[e] = t]
    IN  IF Comp(m, s.twm) /\ Comp(m, s.tot)
        THEN s' = Rest([Position(A, e) EXCEPT !.tot = Conv(m, s.tot), !.held[TranOf(t)] = @ \cup {e}], t)
        ELSE \/ s' = Rest(s, t)                                                         \* no wait allowed
             \/ /\ MyWait(s, t) = {}
                /\ s' = [s EXCEPT !.g[e] = NULLM, !.b[e] = m, !.thr[e] = t, !.wl = Append(@, e), !.twm = Conv(m, @),
                                  !.pc[t] = "wait", !.granted[t] = FALSE]
Convert(t, e) ==
    LET m == s.want[t]  new == Conv(m, s.g[e])
        walk == Comp(new, FoldG(s, HL(s), e, NULLM))
        short == Fast /\ Weak(new) /\ Weak(s.tot)
        ok == IF short THEN TRUE ELSE walk
        S0 == [s EXCEPT !.same = @ /\ ok = walk, !.short = @ \/ short]
    IN  IF s.b[e] # NULLM THEN s' = Rest(s, t)                                          \* a sibling converts it
        ELSE IF new = s.g[e] THEN s' = Rest(s, t)
        ELSE IF ok THEN s' = Rest([S0 EXCEPT !.g[e] = new, !.tot = Conv(m, s.tot)], t)
        ELSE \/ s' = Rest(S0, t)
             \/ LET A == [Unlink(S0, e) EXCEPT !.b[e] = new, !.thr[e] = t, !.tot = Conv(m, s.tot)]
                IN  s' = [Position(A, e) EXCEPT !.pc[t] = "wait", !.granted[t] = FALSE]

Enter(t) ==
    /\ s.pc[t] = "looked"
    /\ LET skip == VARIANT = "first" \/ (Fast /\ Alone(t))
           mine == {e \in InList(s) : TranOf(s.thr[e]) = TranOf(t)}
           e == IF s.found[t] # NONE THEN s.found[t] ELSE IF skip \/ mine = {} THEN NONE ELSE CHOOSE x \in mine : TRUE
       IN  IF e = NONE THEN NewRequester(t)
           ELSE IF e \notin InList(s) THEN s' = Rest(s, t)                              \* a sibling released it
           ELSE Convert(t, e)

(* lock_internal_unlock_entry () with release_flag; not of an entry that a sibling converts *)
Release(t) ==
    /\ s.pc[t] = "idle" /\ MayEnter(t)
    /\ \E e \in s.held[TranOf(t)] :
         /\ s.b[e] = NULLM /\ (~Fast \/ IsLinked(s, e))
         /\ LET A == [Unlink(s, e) EXCEPT !.held[TranOf(t)] = @ \ {e}, !.g[e] = NULLM]
            IN  s' = AfterLeave(Retotal(A, Conv(s.b[e], s.g[e])))
Demote(t) ==                                                                            \* lock_internal_demote_class_lock ()
    /\ s.pc[t] = "idle" /\ MayEnter(t)
    /\ \E e \in s.held[TranOf(t)] :
         /\ s.g[e] = XM /\ s.b[e] = NULLM
         /\ LET A == [s EXCEPT !.g[e] = IXM] IN s' = AfterLeave([A EXCEPT !.tot = FoldGB(A, HL(A), NULLM)])
Timeout(t) == /\ s.pc[t] = "wait" /\ ~s.granted[t]
              /\ s' = [s EXCEPT !.pc[t] = "timedout"]
Cleanup(t) ==                                                                           \* lock_internal_unlock_entry () of a waiter
    /\ s.pc[t] = "timedout"
    /\ LET e == CHOOSE x \in Entries : s.thr[x] = t /\ s.b[x] # NULLM IN
       IF e \in OnQueue(s)
       THEN LET i == CHOOSE k \in 1..Len(s.wl) : s.wl[k] = e
                A == [s EXCEPT !.wl = Without(s.wl, i), !.b[e] = NULLM]
            IN  s' = Rest(IF i = Len(s.wl) THEN [A EXCEPT !.twm = FoldW(A, A.wl, NULLM)]
                          ELSE GrantPartial(A, i, FoldW(A, SubSeq(A.wl, 1, i - 1), NULLM)), t)
       ELSE LET A == [Unlink(s, e) EXCEPT !.b[e] = NULLM] IN s' = Rest(AfterLeave(Retotal(Position(A, e), 0)), t)
Wake(t) == s.pc[t] = "wait" /\ s.granted[t] /\ s' = Rest(s, t)

Next == \E t \in Threads : Look(t) \/ Enter(t) \/ Release(t) \/ Demote(t) \/ Timeout(t) \/ Cleanup(t) \/ Wake(t)
Spec == Init /\ [][Next]_s

---------------------------------------------------------------------------
Heldset == UNION {s.held[x] : x \in Trans}
LinksOK == LET l == HL(s) IN
    /\ Len(l) = Cardinality(InList(s)) /\ InList(s) = Heldset
    /\ \A i \in 1..Len(l) : s.prv[l[i]] = Before(l, i) /\ IsLinked(s, l[i])
    /\ \A e \in Entries \ InList(s) : s.prv[e] = NONE /\ s.nxt[e] = NONE
SameAnswer == s.same                                   \* every shortcut gave what the walk gives
WeakTotalExact == LET f == FoldGB(s, HL(s), NULLM) IN (s.tot \in {2, 3, 4, 6} \/ f \in {2, 3, 4, 6}) => s.tot = f
OneEntryPerTran == \A x \in Trans : Cardinality(s.held[x]) <= 1
NoConflict == \A x, y \in Heldset : TranOf(s.thr[x]) # TranOf(s.thr[y]) => Comp(s.g[x], s.g[y]) \/ Comp(s.g[y], s.g[x])
(* a sleeping first waiter that could be granted is not left asleep *)
NoMissedGrant == (s.wl # <<>> /\ Asleep(s, s.wl[1])) => ~Comp(s.b[s.wl[1]], s.tot)
NeverShort == ~s.short                                 \* sanity: expected to be violated
NeverConvertWait == ~\E e \in InList(s) : s.b[e] # NULLM
=============================================================================
