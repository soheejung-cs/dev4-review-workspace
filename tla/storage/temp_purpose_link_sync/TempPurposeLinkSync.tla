------------------------- MODULE TempPurposeLinkSync -------------------------
(* CBRD-27626 / CUBRID/cubrid#8961: the header link of a permanent volume with
   temporary purposes (②) is written by a linker that holds the extension lock
   (disk_set_link / pgbuf_rv_flush_page), while the checkpoint no longer
   synchronizes ② and the page buffer writes ② without DWB.
   One linker L, one checkpoint C, one background flusher F, and a crash that
   may happen at any state.  FIX picks the code version:
     "develop"     : linker flushes with pgbuf_flush, no fsync of ②; checkpoint
                     does not synchronize ② either (DWB on: dwb_synchronize sees
                     no ② page)
     "nobarrier"   : PR without commit 5 (linker fsyncs, checkpoint does not wait)
     "noflushwait" : PR without commit 8 (pgbuf_flush instead of pgbuf_flush_and_wait)
     "pr"          : PR head 6af016814                                          *)
EXTENDS Naturals

CONSTANT FIX

VARIABLES
  lockL,        \* linker holds the extension lock
  pcL,          \* linker step
  pcC,          \* checkpoint step
  pcF,          \* background flusher step
  ver,          \* page content in the buffer: "old" | "new"
  dirty,        \* BCB dirty
  latchedW,     \* linker holds the write latch on the header page
  flushing,     \* a flush of the page is in progress (F)
  snap,         \* content F copied when it started flushing
  osVer,        \* content in the OS page cache (written, not synchronized)
  diskVer,      \* content on disk (synchronized)
  logged,       \* the link log record is appended
  loggedAtC1,   \* the link record precedes newchkpt_lsa
  dirtyAtC2,    \* the page was still dirty (with the link) when the checkpoint took its redo LSA
  ckptDone      \* the checkpoint record is written: recovery starts at its redo LSA

vars == <<lockL, pcL, pcC, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer,
          logged, loggedAtC1, dirtyAtC2, ckptDone>>

Init ==
  /\ lockL = FALSE /\ pcL = "idle" /\ pcC = "start" /\ pcF = "idle"
  /\ ver = "old" /\ dirty \in BOOLEAN /\ latchedW = FALSE /\ flushing = FALSE
  /\ snap = "old" /\ osVer = "old" /\ diskVer = "old"
  /\ logged = FALSE /\ loggedAtC1 = FALSE /\ dirtyAtC2 = FALSE /\ ckptDone = FALSE

(* ---- linker: disk_set_link () under disk_Cache->mutex_extend ---- *)
LLock ==   \* disk_add_volume: disk_lock_extend ()
  /\ pcL = "idle" /\ ~lockL /\ lockL' = TRUE /\ pcL' = "locked"
  /\ UNCHANGED <<pcC, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

LModify == \* disk_set_link: fix WRITE, set next volume, log_append_undoredo, set dirty
  /\ pcL = "locked" /\ pcL' = "modified"
  /\ latchedW' = TRUE /\ ver' = "new" /\ dirty' = TRUE /\ logged' = TRUE
  /\ UNCHANGED <<lockL, pcC, pcF, flushing, snap, osVer, diskVer, loggedAtC1, dirtyAtC2, ckptDone>>

(* develop / noflushwait: pgbuf_flush -- if another thread is flushing, wait for
   that flush and return (pgbuf_bcb_safe_flush_internal), else write now *)
LFlushOld ==
  /\ pcL = "modified" /\ FIX \in {"develop", "noflushwait"}
  /\ ~flushing
  /\ IF dirty /\ pcF = "idle"
       THEN /\ osVer' = ver /\ dirty' = FALSE /\ pcL' = "flushed"
       ELSE /\ UNCHANGED <<osVer, dirty>> /\ pcL' = "flushed"
  /\ UNCHANGED <<lockL, pcC, pcF, ver, latchedW, flushing, snap, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

LFlushOldWait == \* the wait itself: blocked while F flushes (pgbuf_block_bcb PGBUF_LATCH_FLUSH)
  /\ pcL = "modified" /\ FIX \in {"develop", "noflushwait"} /\ flushing
  /\ pcL' = "waitflush"
  /\ UNCHANGED <<lockL, pcC, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

LWokenOld ==   \* woken when F ends: returns without writing again
  /\ pcL = "waitflush" /\ ~flushing /\ pcL' = "flushed"
  /\ UNCHANGED <<lockL, pcC, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

(* pr / nobarrier: pgbuf_flush_and_wait -- loop while dirty or flushing *)
LFlushWait ==
  /\ pcL = "modified" /\ FIX \in {"pr", "nobarrier"}
  /\ ~flushing
  /\ IF dirty THEN /\ osVer' = ver /\ dirty' = FALSE ELSE UNCHANGED <<osVer, dirty>>
  /\ pcL' = "flushed"
  /\ UNCHANGED <<lockL, pcC, pcF, ver, latchedW, flushing, snap, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

LUnfix ==  \* pgbuf_unfix
  /\ pcL = "flushed" /\ latchedW /\ latchedW' = FALSE /\ pcL' = "unfixed"
  /\ UNCHANGED <<lockL, pcC, pcF, ver, dirty, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

LSync ==   \* disk_sync_if_temporary_purpose: fileio_synchronize (develop: none)
  /\ pcL = "unfixed" /\ pcL' = "synced"
  /\ IF FIX = "develop" THEN UNCHANGED diskVer ELSE diskVer' = osVer
  /\ UNCHANGED <<lockL, pcC, pcF, ver, dirty, latchedW, flushing, snap, osVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

LUnlock == \* disk_unlock_extend
  /\ pcL = "synced" /\ lockL' = FALSE /\ pcL' = "done"
  /\ UNCHANGED <<pcC, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

(* ---- background flusher: pgbuf_bcb_flush_with_wal on a page not write-latched ---- *)
FStart ==
  /\ pcF = "idle" /\ dirty /\ ~latchedW /\ ~flushing
  /\ flushing' = TRUE /\ snap' = ver /\ dirty' = FALSE /\ pcF' = "writing"
  /\ UNCHANGED <<lockL, pcL, pcC, ver, latchedW, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

FEnd ==
  /\ pcF = "writing" /\ osVer' = snap /\ flushing' = FALSE /\ pcF' = "idle"
  /\ UNCHANGED <<lockL, pcL, pcC, ver, dirty, latchedW, snap, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

(* ---- checkpoint: logpb_checkpoint ---- *)
C1 ==  \* newchkpt_lsa taken under LOG_CS
  /\ pcC = "start" /\ loggedAtC1' = logged /\ pcC' = "flush"
  /\ UNCHANGED <<lockL, pcL, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, dirtyAtC2, ckptDone>>

C2 ==  \* pgbuf_flush_checkpoint: a page with the link before newchkpt is flushed when it can be;
       \* a write-latched one is left and keeps the redo LSA at or before it
  /\ pcC = "flush" /\ pcC' = "sync"
  /\ IF loggedAtC1 /\ dirty /\ ~latchedW /\ ~flushing
       THEN /\ osVer' = ver /\ dirty' = FALSE /\ dirtyAtC2' = FALSE
       ELSE /\ UNCHANGED <<osVer, dirty>> /\ dirtyAtC2' = (loggedAtC1 /\ (dirty \/ flushing))
  /\ UNCHANGED <<lockL, pcL, pcF, ver, latchedW, flushing, snap, diskVer, logged, loggedAtC1, ckptDone>>

C3 ==  \* fileio_synchronize_all + per volume dwb_synchronize: ② is not synchronized
       \* (develop with DWB: dwb_synchronize sees no ② page)
  /\ pcC = "sync" /\ pcC' = "barrier"
  /\ UNCHANGED <<lockL, pcL, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

C4 ==  \* disk_lock_extend (); disk_unlock_extend ();  (commit 5)
  /\ pcC = "barrier"
  /\ (FIX \in {"pr", "noflushwait"}) => ~lockL
  /\ pcC' = "record"
  /\ UNCHANGED <<lockL, pcL, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2, ckptDone>>

C5 ==  \* the checkpoint record is forced: recovery starts after the link record unless C2 left it dirty
  /\ pcC = "record" /\ ckptDone' = TRUE /\ pcC' = "end"
  /\ UNCHANGED <<lockL, pcL, pcF, ver, dirty, latchedW, flushing, snap, osVer, diskVer, logged, loggedAtC1, dirtyAtC2>>

Terminated == pcL = "done" /\ pcC = "end" /\ pcF = "idle" /\ UNCHANGED vars

Next == Terminated \/ LLock \/ LModify \/ LFlushOld \/ LFlushOldWait \/ LWokenOld \/ LFlushWait \/ LUnfix \/ LSync \/ LUnlock
        \/ FStart \/ FEnd \/ C1 \/ C2 \/ C3 \/ C4 \/ C5

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ ver \in {"old", "new"} /\ osVer \in {"old", "new"} /\ diskVer \in {"old", "new"} /\ snap \in {"old", "new"}
  /\ lockL \in BOOLEAN /\ dirty \in BOOLEAN /\ flushing \in BOOLEAN

(* A crash now: the link survives when its page is on disk, or when recovery
   replays its record (the checkpoint did not pass it).  Checked once the linker
   has finished its system operation (the sysop is committed). *)
LinkSurvivesCrash ==
  (pcL = "done" /\ ckptDone /\ loggedAtC1 /\ ~dirtyAtC2) => diskVer = "new"

(* the moment the checkpoint record is written, the link it passes (its record precedes
   newchkpt_lsa and the page was not left dirty) is on disk: a crash right after it
   would neither replay the record nor find the page *)
NoCkptPassesUnsyncedLink ==
  (ckptDone /\ loggedAtC1 /\ ~dirtyAtC2 /\ pcL # "idle") => diskVer = "new"
=============================================================================
