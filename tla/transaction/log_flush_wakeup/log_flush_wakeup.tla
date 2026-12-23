-------------------------- MODULE log_flush_wakeup --------------------------
(* The log flush daemon going to sleep against commits that ask for a flush.
   Daemon: looper::put_to_sleep () -> waiter::wait_for (); log_flush_execute ().
   Commit: logpb_flush_pages () -> log_wakeup_log_flush_daemon () -> waiter::wakeup ().
   The timed wake (1 s) is left out: a state only it can end is the stall. *)
EXTENDS Naturals, FiniteSets
CONSTANTS Commits,    \* committing sessions
          MaxTxn,     \* commits of each session
          RECHECK,    \* the daemon reads the request again after it is marked as sleeping
          ORDERED     \* m_status is a sequentially consistent atomic; FALSE: its store may pass the later load (x86)
VARIABLES flag, status, buffered, mtx, gc, dpc, cpc, need, served, appended, left
vars == <<flag, status, buffered, mtx, gc, dpc, cpc, need, served, appended, left>>
None == "none"
Init == /\ flag = FALSE /\ status = "RUNNING" /\ buffered = FALSE /\ mtx = None /\ gc = None
        /\ dpc = "exec" /\ cpc = [c \in Commits |-> "idle"] /\ need = [c \in Commits |-> 0]
        /\ served = 0 /\ appended = 0 /\ left = [c \in Commits |-> MaxTxn]
(* ---- daemon ---- *)
Exec == /\ dpc = "exec"                                 \* log_flush_execute: no request -> return; else drain and sync
        /\ IF flag THEN served' = appended /\ dpc' = "bcast" ELSE served' = served /\ dpc' = "period"
        /\ UNCHANGED <<flag, status, buffered, mtx, gc, cpc, need, appended, left>>
Bcast == /\ dpc = "bcast" /\ gc = None                  \* log_release_commit_waiters, under gc_mutex
         /\ flag' = FALSE /\ dpc' = "period"
         /\ cpc' = [c \in Commits |-> IF cpc[c] = "gcwait" THEN "check" ELSE cpc[c]]
         /\ UNCHANGED <<status, buffered, mtx, gc, need, served, appended, left>>
Period == /\ dpc = "period"                             \* log_get_log_group_commit_interval: 0 or 1000 ms
          /\ dpc' = IF flag THEN "exec" ELSE "lock"
          /\ UNCHANGED <<flag, status, buffered, mtx, gc, cpc, need, served, appended, left>>
Mark == /\ dpc = "lock" /\ mtx = None                   \* lock (m_mutex); goto_sleep ()
        /\ mtx' = "daemon" /\ dpc' = "marked"
        /\ IF ORDERED THEN status' = "SLEEPING" /\ buffered' = FALSE ELSE status' = status /\ buffered' = TRUE
        /\ UNCHANGED <<flag, gc, cpc, need, served, appended, left>>
Drain == /\ buffered /\ status' = "SLEEPING" /\ buffered' = FALSE      \* the store buffer empties at any time
         /\ UNCHANGED <<flag, mtx, gc, dpc, cpc, need, served, appended, left>>
Recheck == /\ dpc = "marked"
           /\ IF RECHECK /\ flag
              THEN status' = "RUNNING" /\ buffered' = FALSE /\ mtx' = None /\ dpc' = "exec"
              ELSE UNCHANGED <<status, buffered, mtx>> /\ dpc' = "towait"
           /\ UNCHANGED <<flag, gc, cpc, need, served, appended, left>>
CondWait == /\ dpc = "towait" /\ ~buffered               \* the unlock inside the wait orders the store
            /\ mtx' = None /\ dpc' = "asleep"
            /\ UNCHANGED <<flag, status, buffered, gc, cpc, need, served, appended, left>>
Wake == /\ dpc = "asleep" /\ status = "AWAKENING" /\ mtx = None
        /\ status' = "RUNNING" /\ dpc' = "exec"
        /\ UNCHANGED <<flag, buffered, mtx, gc, cpc, need, served, appended, left>>
(* ---- commit ---- *)
Append(c) == /\ cpc[c] = "idle" /\ left[c] > 0
             /\ appended' = appended + 1 /\ need' = [need EXCEPT ![c] = appended + 1]
             /\ left' = [left EXCEPT ![c] = @ - 1] /\ cpc' = [cpc EXCEPT ![c] = "check"]
             /\ UNCHANGED <<flag, status, buffered, mtx, gc, dpc, served>>
Check(c) == /\ cpc[c] = "check" /\ gc = None             \* gc_mutex, logpb_need_wal
            /\ IF served >= need[c] THEN gc' = None /\ cpc' = [cpc EXCEPT ![c] = "idle"]
                                    ELSE gc' = c /\ cpc' = [cpc EXCEPT ![c] = "ask"]
            /\ UNCHANGED <<flag, status, buffered, mtx, dpc, need, served, appended, left>>
Ask(c) == /\ cpc[c] = "ask" /\ flag' = TRUE /\ cpc' = [cpc EXCEPT ![c] = "wakeup"]
          /\ UNCHANGED <<status, buffered, mtx, gc, dpc, need, served, appended, left>>
Peek(c) == /\ cpc[c] = "wakeup"                          \* wakeup (): early out without the mutex
           /\ cpc' = [cpc EXCEPT ![c] = IF status = "SLEEPING" THEN "wlock" ELSE "sleep"]
           /\ UNCHANGED <<flag, status, buffered, mtx, gc, dpc, need, served, appended, left>>
Notify(c) == /\ cpc[c] = "wlock" /\ mtx = None
             /\ status' = IF status = "SLEEPING" THEN "AWAKENING" ELSE status
             /\ cpc' = [cpc EXCEPT ![c] = "sleep"]
             /\ UNCHANGED <<flag, buffered, mtx, gc, dpc, need, served, appended, left>>
GcWait(c) == /\ cpc[c] = "sleep" /\ gc' = None /\ cpc' = [cpc EXCEPT ![c] = "gcwait"]
             /\ UNCHANGED <<flag, status, buffered, mtx, dpc, need, served, appended, left>>
Next == \/ Exec \/ Bcast \/ Period \/ Mark \/ Drain \/ Recheck \/ CondWait \/ Wake
        \/ \E c \in Commits : Append(c) \/ Check(c) \/ Ask(c) \/ Peek(c) \/ Notify(c) \/ GcWait(c)
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)
(* a request nobody will hear: the daemon sleeps, the request is set and no commit is still on its way to wake it *)
NoStall == ~(dpc = "asleep" /\ status = "SLEEPING" /\ flag /\ \A c \in Commits : cpc[c] \notin {"wakeup", "wlock"})
Mutex == (dpc \in {"marked", "towait"}) => mtx = "daemon"
Done == \A c \in Commits : left[c] = 0 /\ cpc[c] = "idle"
EveryCommitEnds == <>Done
=============================================================================
