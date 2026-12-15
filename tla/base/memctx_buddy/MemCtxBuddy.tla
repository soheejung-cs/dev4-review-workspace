------------------------------ MODULE MemCtxBuddy ------------------------------
(* CBRD-28848, PR#9229 redesign: the backend of the memory contexts.
   One unit (the metadata of 1 MiB of a segment, never unmapped, reused), which describes segment 1 or segment 2
   or nothing; a buddy system over its NPages pages; threads that take blocks into contexts, let them go and free
   ANY address at ANY time (late frees included).  What is checked: the buddy invariants, and that a free reads the
   memory of an address -- its chunk header -- only when the address lies in a block a context of the reading thread
   holds, in a segment that is mapped.

   Code: src/base/memory_context.c ("segments"), memory_context.h (memctx_free_routed). *)
EXTENDS Naturals, FiniteSets

CONSTANTS Threads,      \* the threads
          Segs,         \* the addresses a segment may be mapped at (the unit is reused for each)
          MaxOrder,     \* a unit is 2^MaxOrder pages, one block at most
          FORGET,       \* TRUE: a thread forgets the block it freed into last when it lets the block go (the code,
                        \*       memctx_block_put ())
          IN_BLOCK      \* TRUE: the first backend -- the block's header inside the block, read once the address is
                        \*       found to be the backend's

NPages == 2 ^ MaxOrder
Pages == 0 .. (NPages - 1)
Orders == 0 .. MaxOrder
Size(o) == 2 ^ o
POOL == "pool"

VARIABLES seg,      \* the unit and its segment: "none" (retired, nothing mapped), "init" (pages written), "based"
                    \* (base stored), "pub" (page map entry stored), "unpub" (entry cleared), "cleared" (pages
                    \* cleared), "debased" (base cleared; munmap follows)
          cur,      \* the segment the unit is being set up for / describes
          blocks,   \* the blocks that tile the unit: [s: start page, o: order, h: holder, att: a context holds it]
          last,     \* last[t]: the block the thread freed into last (ts->free_base/free_size/free_ctx), or NoBlock
          pc, ptr, ord,     \* a thread's free in progress: its step, the address [s, i], the order it loaded
          bad       \* "none", or what a free read that it must not

vars == <<seg, cur, blocks, last, pc, ptr, ord, bad>>

Addrs == [s : Segs, i : Pages]
NoBlock == [s |-> 0, b |-> 0, o |-> 0]

(* ---- what the tables say (memory outside the segment: loads never fault) ---- *)
PagesValid == seg \in {"init", "based", "pub", "unpub"}
Base == IF seg \in {"based", "pub", "unpub", "cleared"} THEN cur ELSE 0
PageMap(s) == seg = "pub" /\ cur = s
Mapped(s) == seg # "none" /\ cur = s

BlockAt(i) == CHOOSE b \in blocks : b.s <= i /\ i < b.s + Size(b.o)
Held(b) == b.h # POOL
\* a page byte: held (HEAD or INNER, with the block's order) or not
PageHeld(i) == PagesValid /\ Held(BlockAt(i))
PageOrder(i) == BlockAt(i).o
\* the first word of the head at page index h: a thread only while a context of it holds the block starting there
Owner(h) == IF PagesValid /\ \E b \in blocks : b.s = h /\ b.att THEN (CHOOSE b \in blocks : b.s = h).h ELSE "nil"

(* ---- the pool, under its lock: each action one critical section ---- *)
\* memctx_segment_new_buddy (): the unit's pages, then its base, then the page map entry
GrowInit(s) == /\ seg = "none"
               /\ seg' = "init" /\ cur' = s
               /\ blocks' = {[s |-> 0, o |-> MaxOrder, h |-> POOL, att |-> FALSE]}
               /\ UNCHANGED <<last, pc, ptr, ord, bad>>
GrowBase == seg = "init" /\ seg' = "based" /\ UNCHANGED <<cur, blocks, last, pc, ptr, ord, bad>>
GrowPublish == seg = "based" /\ seg' = "pub" /\ UNCHANGED <<cur, blocks, last, pc, ptr, ord, bad>>

\* memctx_pool_get () / memctx_buddy_take (): a free block of order >= o is split down to o
Split(b, o) == {[s |-> b.s, o |-> o, h |-> POOL, att |-> FALSE]}
               \cup {[s |-> b.s + Size(k), o |-> k, h |-> POOL, att |-> FALSE] : k \in o .. (b.o - 1)}
Get(t, o) == /\ seg = "pub" /\ pc[t] = "idle"
             /\ \E b \in blocks :
                  /\ b.h = POOL /\ b.o >= o
                  /\ blocks' = (((blocks \ {b}) \cup Split(b, o)) \ {[s |-> b.s, o |-> o, h |-> POOL, att |-> FALSE]})
                               \cup {[s |-> b.s, o |-> o, h |-> t, att |-> FALSE]}
             /\ UNCHANGED <<seg, cur, last, pc, ptr, ord, bad>>

\* memctx_attach_block (): the head's context, then its owner (one store a free can see)
Attach(t) == /\ pc[t] = "idle"
             /\ \E b \in blocks : /\ b.h = t /\ ~b.att
                                  /\ blocks' = (blocks \ {b}) \cup {[b EXCEPT !.att = TRUE]}
             /\ UNCHANGED <<seg, cur, last, pc, ptr, ord, bad>>

\* memctx_block_put (): the thread's own shortcut to the block goes, the owner is cleared; the block is the thread's
\* cache's
Detach(t) == /\ pc[t] = "idle"
             /\ \E b \in blocks : /\ b.h = t /\ b.att
                                  /\ blocks' = (blocks \ {b}) \cup {[b EXCEPT !.att = FALSE]}
                                  /\ last' = IF FORGET /\ last[t] = [s |-> cur, b |-> b.s, o |-> b.o]
                                               THEN [last EXCEPT ![t] = NoBlock] ELSE last
             /\ UNCHANGED <<seg, cur, pc, ptr, ord, bad>>

\* memctx_pool_put () / memctx_buddy_free (): free, then merged with its buddy while that is free in the same order
RECURSIVE Merged(_, _, _)
Merged(F, s, o) ==
  LET buddy == IF (s \div Size(o)) % 2 = 0 THEN s + Size(o) ELSE s - Size(o)
      bb == [s |-> buddy, o |-> o, h |-> POOL, att |-> FALSE]
  IN IF o < MaxOrder /\ bb \in F
       THEN Merged(F \ {bb}, IF buddy < s THEN buddy ELSE s, o + 1)
       ELSE F \cup {[s |-> s, o |-> o, h |-> POOL, att |-> FALSE]}
Put(t) == /\ pc[t] = "idle" /\ seg = "pub"
          /\ \E b \in blocks : /\ b.h = t /\ ~b.att
                               /\ blocks' = Merged(blocks \ {b}, b.s, b.o)
          /\ UNCHANGED <<seg, cur, last, pc, ptr, ord, bad>>

\* memctx_pool_trim () / memctx_segment_unpublish (), memctx_unit_retire (): nothing of the segment is held; the page
\* map entry first, then the pages, then the base; munmap after the lock
AllFree == blocks = {[s |-> 0, o |-> MaxOrder, h |-> POOL, att |-> FALSE]}
Unpublish == seg = "pub" /\ AllFree /\ seg' = "unpub" /\ UNCHANGED <<cur, blocks, last, pc, ptr, ord, bad>>
ClearPages == seg = "unpub" /\ seg' = "cleared" /\ UNCHANGED <<cur, blocks, last, pc, ptr, ord, bad>>
ClearBase == seg = "cleared" /\ seg' = "debased" /\ UNCHANGED <<cur, blocks, last, pc, ptr, ord, bad>>
Unmap == seg = "debased" /\ seg' = "none" /\ blocks' = {} /\ UNCHANGED <<cur, last, pc, ptr, ord, bad>>

(* ---- a free (or a liveness test, a realloc) of any address, on any thread, no lock ---- *)
Refuse(t) == pc' = [pc EXCEPT ![t] = "idle"]

\* memctx_free_routed (): an address in the block the thread freed into last goes straight to the chunk header; any
\* other asks the page map
InLast(t, a) == last[t] # NoBlock /\ a.s = last[t].s /\ a.i >= last[t].b /\ a.i < last[t].b + Size(last[t].o)
FreeStart(t, a) ==
  /\ pc[t] = "idle"
  /\ ptr' = [ptr EXCEPT ![t] = a]
  /\ IF InLast(t, a)
       THEN pc' = [pc EXCEPT ![t] = "read"] /\ ord' = [ord EXCEPT ![t] = last[t].o]
       ELSE /\ UNCHANGED ord
            /\ IF PageMap(a.s) THEN pc' = [pc EXCEPT ![t] = IF IN_BLOCK THEN "read" ELSE "page"] ELSE Refuse(t)
  /\ UNCHANGED <<seg, cur, blocks, last, bad>>

\* memctx_unit_page (): the page's state
FreePage(t) ==
  /\ pc[t] = "page"
  /\ IF PageHeld(ptr[t].i)
       THEN pc' = [pc EXCEPT ![t] = "head"] /\ ord' = [ord EXCEPT ![t] = PageOrder(ptr[t].i)]
       ELSE Refuse(t) /\ UNCHANGED ord
  /\ UNCHANGED <<seg, cur, blocks, last, ptr, bad>>

\* memctx_unit_head () and the load of its first word, compared with the thread's own state
HeadOf(i, o) == i - (i % Size(o))
FreeHead(t) ==
  /\ pc[t] = "head"
  /\ IF Owner(HeadOf(ptr[t].i, ord[t])) = t THEN pc' = [pc EXCEPT ![t] = "read"] ELSE Refuse(t)
  /\ UNCHANGED <<seg, cur, blocks, last, ptr, ord, bad>>

\* the context the head names and the chunk header before the address: memory of the segment itself.  Right only if
\* the address lies in a block a context of this thread holds, whose head is the one the thread went by, in a segment
\* that is mapped at the address.
ReadOk(t) ==
  /\ Mapped(ptr[t].s) /\ PagesValid
  /\ LET b == BlockAt(ptr[t].i) IN b.h = t /\ b.att /\ (IN_BLOCK \/ b.s = HeadOf(ptr[t].i, ord[t]))
\* ... and the block is remembered for the next free (not by the first backend, which had no such shortcut)
FreeRead(t) ==
  /\ pc[t] = "read"
  /\ bad' = IF ReadOk(t) THEN bad ELSE "read"
  /\ last' = IF ReadOk(t) /\ ~IN_BLOCK
              THEN [last EXCEPT ![t] = [s |-> ptr[t].s, b |-> BlockAt(ptr[t].i).s, o |-> BlockAt(ptr[t].i).o]]
              ELSE last
  /\ Refuse(t)
  /\ UNCHANGED <<seg, cur, blocks, ptr, ord>>

Init == /\ seg = "none" /\ cur \in Segs /\ blocks = {}
        /\ last = [t \in Threads |-> NoBlock]
        /\ pc = [t \in Threads |-> "idle"]
        /\ ptr = [t \in Threads |-> CHOOSE a \in Addrs : TRUE]
        /\ ord = [t \in Threads |-> 0]
        /\ bad = "none"

Next == \/ \E s \in Segs : GrowInit(s)
        \/ GrowBase \/ GrowPublish \/ Unpublish \/ ClearPages \/ ClearBase \/ Unmap
        \/ \E t \in Threads : \/ \E o \in Orders : Get(t, o)
                              \/ Attach(t) \/ Detach(t) \/ Put(t)
                              \/ \E a \in Addrs : FreeStart(t, a)
                              \/ FreePage(t) \/ FreeHead(t) \/ FreeRead(t)

Spec == Init /\ [][Next]_vars

(* ---- properties ---- *)
TypeOK == /\ seg \in {"none", "init", "based", "pub", "unpub", "cleared", "debased"}
          /\ cur \in Segs
          /\ \A b \in blocks : b.s \in Pages /\ b.o \in Orders /\ b.h \in Threads \cup {POOL} /\ b.att \in BOOLEAN
          /\ pc \in [Threads -> {"idle", "page", "head", "read"}]
          /\ bad \in {"none", "read"}

\* (B3) the blocks tile the unit, each aligned to its size
Tiling == seg # "none" =>
            /\ \A i \in Pages : Cardinality({b \in blocks : b.s <= i /\ i < b.s + Size(b.o)}) = 1
            /\ \A b \in blocks : b.s % Size(b.o) = 0
\* (B3) no two buddies are free in the same order: a put merged them
NoFreeBuddies == \A b1, b2 \in blocks :
                   (b1 # b2 /\ b1.h = POOL /\ b2.h = POOL /\ b1.o = b2.o /\ b1.o < MaxOrder)
                     => (b1.s \div Size(b1.o + 1)) # (b2.s \div Size(b2.o + 1))
\* (B2) a head names a thread only while a context of that thread holds its block
OwnerHolds == \A b \in blocks : b.att => b.h \in Threads
\* (B4) a segment is unpublished only with nothing of it held
UnmapOnlyFree == seg \in {"unpub", "cleared", "debased"} => \A b \in blocks : b.h = POOL
\* a free read the memory of an address only when its thread holds the address's block in a mapped segment
NoBadRead == bad = "none"
\* what a thread remembers is a block a context of it holds, in the segment mapped now
LastIsHeld == FORGET => \A t \in Threads :
                last[t] # NoBlock => /\ Mapped(last[t].s) /\ PagesValid
                                     /\ [s |-> last[t].b, o |-> last[t].o, h |-> t, att |-> TRUE] \in blocks
================================================================================
