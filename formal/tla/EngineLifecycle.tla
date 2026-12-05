--------------------------- MODULE EngineLifecycle ---------------------------
(*
 * TLA+ formal specification of Modern LevelDB's dual-lane Flush / Compaction /
 * ManualCompaction / WriteQueue / DeeperLevelFlush / Close concurrency and
 * condition-variable coordination protocol.
 *
 * Models:
 *   - src/engine/write_path.cc (WriteQueue leader/follower FIFO & sync grouping)
 *   - src/engine/database_write.cc (MakeRoomForWrite stall, SwitchMemTable)
 *   - src/engine/database_background.cc (RunDualLaneTask, FlushImmutable,
 *     deeper-level flush gate, BackgroundCompaction, CompactRange manual wait,
 *     MaybeScheduleBackgroundWork)
 *   - src/metadata/version_set.cc (manifest_writing_ serialization in LogAndApply)
 *   - src/engine/database.cc (Close draining all scheduled/running background work)
 *)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS
    MaxImm,                   \* Max immutable queue depth (e.g., 1)
    WriteStallL0,             \* L0 threshold stalling writers (e.g., 2)
    CompactionTriggerL0,      \* L0 threshold scheduling background compaction (e.g., 1)
    InjectDeeperOverlapBug,   \* FALSE for real code; TRUE omits !HasActiveCompaction() on deeper-level flush
    InjectDeadlockCloseBug    \* FALSE for real code; TRUE causes Close() to wait on writers while stalled writer waits on Close()

ASSUME MaxImm >= 1
ASSUME WriteStallL0 >= 1
ASSUME CompactionTriggerL0 >= 1
ASSUME InjectDeeperOverlapBug \in BOOLEAN
ASSUME InjectDeadlockCloseBug \in BOOLEAN

Writers == {1, 2, 3}

VARIABLES
    (* --- WriteQueue & writer states --- *)
    wState,          \* [w \in Writers -> "Idle" | "Queued" | "Stalled" | "Done"]
    wQueue,          \* FIFO sequence of queued writers

    (* --- LSM buffer & L0 counters --- *)
    immCount,        \* 0..MaxImm
    l0Count,         \* 0..WriteStallL0 + 1

    (* --- Background & manual compaction coordination --- *)
    flushState,      \* "Idle" | "Scheduled" | "Building" | "WaitManifest" | "Committing"
    flushDeeper,     \* BOOLEAN: flush_committing_deeper_level_
    compState,       \* "Idle" | "Scheduled" | "WaitDeeper" | "WaitManifest" | "Committing"
    manualState,     \* "Idle" | "Waiting" | "WaitDeeper" | "WaitManifest" | "Committing" | "Done"
    manualWaiting,   \* 0..1 (manual_compactions_waiting_)
    manualActive,    \* BOOLEAN (manual_compaction_active_)
    manifestOwner,   \* "None" | "Flush" | "Compaction" | "Manual"

    (* --- Shutdown state --- *)
    closeState,      \* "Idle" | "Closing" | "Done"
    closing          \* BOOLEAN (closing_)

vars == <<
    wState, wQueue, immCount, l0Count,
    flushState, flushDeeper, compState,
    manualState, manualWaiting, manualActive, manifestOwner,
    closeState, closing
>>

HasActiveCompaction ==
    compState /= "Idle" \/ manualActive

HasScheduledBackgroundWork ==
    flushState /= "Idle" \/ compState /= "Idle" \/ manualActive

NeedsCompaction ==
    l0Count >= CompactionTriggerL0

CanScheduleCompaction ==
    ~manualActive /\ manualWaiting = 0 /\ NeedsCompaction

CanRunBackgroundWork ==
    ~closing

NextFlushAfterSchedule(curFlush, curImm, isClosing) ==
    IF ~isClosing /\ curFlush = "Idle" /\ curImm > 0
    THEN "Scheduled"
    ELSE curFlush

NextCompAfterSchedule(curComp, curManualActive, curManualWaiting, curL0, isClosing) ==
    IF ~isClosing /\ curComp = "Idle" /\ ~curManualActive /\ curManualWaiting = 0 /\ curL0 >= CompactionTriggerL0
    THEN "Scheduled"
    ELSE curComp

Init ==
    /\ wState = [w \in Writers |-> "Idle"]
    /\ wQueue = <<>>
    /\ immCount = 0
    /\ l0Count = 0
    /\ flushState = "Idle"
    /\ flushDeeper = FALSE
    /\ compState = "Idle"
    /\ manualState = "Idle"
    /\ manualWaiting = 0
    /\ manualActive = FALSE
    /\ manifestOwner = "None"
    /\ closeState = "Idle"
    /\ closing = FALSE

(* ==================== WRITER ACTIONS ==================== *)

WriterEnqueue(w) ==
    /\ wState[w] = "Idle"
    /\ wState' = [wState EXCEPT ![w] = "Queued"]
    /\ wQueue' = Append(wQueue, w)
    /\ UNCHANGED <<
           immCount, l0Count, flushState, flushDeeper, compState,
           manualState, manualWaiting, manualActive, manifestOwner,
           closeState, closing
       >>

WriterLeaderRun ==
    /\ Len(wQueue) > 0
    /\ LET leader == Head(wQueue) IN
        /\ wState[leader] \in {"Queued", "Stalled"}
        /\ IF closing /\ ~InjectDeadlockCloseBug
           THEN
               /\ wState' = [wState EXCEPT ![leader] = "Done"]
               /\ wQueue' = Tail(wQueue)
               /\ UNCHANGED <<
                      immCount, l0Count, flushState, flushDeeper, compState,
                      manualState, manualWaiting, manualActive, manifestOwner,
                      closeState, closing
                  >>
           ELSE IF (immCount >= MaxImm \/ l0Count >= WriteStallL0)
           THEN
               /\ wState[leader] = "Queued"
               /\ wState' = [wState EXCEPT ![leader] = "Stalled"]
               /\ UNCHANGED <<
                      wQueue, immCount, l0Count, flushState, flushDeeper, compState,
                      manualState, manualWaiting, manualActive, manifestOwner,
                      closeState, closing
                  >>
           ELSE
               /\ LET
                      grouped == { wQueue[i] : i \in 1..Len(wQueue) }
                      newImm == immCount + 1
                  IN
                   /\ wState' = [w \in Writers |-> IF w \in grouped THEN "Done" ELSE wState[w]]
                   /\ wQueue' = <<>>
                   /\ immCount' = newImm
                   /\ flushState' = NextFlushAfterSchedule(flushState, newImm, closing)
                   /\ compState' = NextCompAfterSchedule(compState, manualActive, manualWaiting, l0Count, closing)
               /\ UNCHANGED <<
                      l0Count, flushDeeper, manualState, manualWaiting, manualActive,
                      manifestOwner, closeState, closing
                  >>

(* ==================== BACKGROUND FLUSH LANE ==================== *)

FlushBeginBuild ==
    /\ flushState = "Scheduled"
    /\ IF CanRunBackgroundWork /\ immCount > 0
       THEN
           /\ flushState' = "Building"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushDeeper, compState,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>
       ELSE
           /\ flushState' = NextFlushAfterSchedule("Idle", immCount, closing)
           /\ compState' = NextCompAfterSchedule(compState, manualActive, manualWaiting, l0Count, closing)
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushDeeper,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>

FlushAcquireManifest(chooseDeeper) ==
    /\ flushState = "Building"
    /\ IF closing
       THEN
           /\ flushState' = "Idle"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushDeeper, compState,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>
       ELSE
           /\ LET
                  allowDeeper == IF InjectDeeperOverlapBug THEN TRUE ELSE ~HasActiveCompaction
                  isDeeper == chooseDeeper /\ allowDeeper
              IN
               /\ flushDeeper' = isDeeper
               /\ flushState' = "WaitManifest"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, compState,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>

FlushEnterManifest ==
    /\ flushState = "WaitManifest"
    /\ manifestOwner = "None"
    /\ manifestOwner' = "Flush"
    /\ flushState' = "Committing"
    /\ UNCHANGED <<
           wState, wQueue, immCount, l0Count, flushDeeper, compState,
           manualState, manualWaiting, manualActive, closeState, closing
       >>

FlushFinishCommit ==
    /\ flushState = "Committing"
    /\ manifestOwner = "Flush"
    /\ LET
           newImm == immCount - 1
           newL0 == IF flushDeeper THEN l0Count ELSE l0Count + 1
       IN
        /\ manifestOwner' = "None"
        /\ flushDeeper' = FALSE
        /\ immCount' = newImm
        /\ l0Count' = newL0
        /\ flushState' = NextFlushAfterSchedule("Idle", newImm, closing)
        /\ compState' = NextCompAfterSchedule(compState, manualActive, manualWaiting, newL0, closing)
        /\ wState' = [w \in Writers |-> IF wState[w] = "Stalled" THEN "Queued" ELSE wState[w]]
    /\ UNCHANGED <<
           wQueue, manualState, manualWaiting, manualActive, closeState, closing
       >>

(* ==================== BACKGROUND COMPACTION LANE ==================== *)

CompactionBegin ==
    /\ compState = "Scheduled"
    /\ IF CanRunBackgroundWork /\ l0Count >= CompactionTriggerL0
       THEN
           /\ compState' = "WaitDeeper"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushState, flushDeeper,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>
       ELSE
           /\ compState' = "Idle"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushState, flushDeeper,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>

CompactionPassDeeper ==
    /\ compState = "WaitDeeper"
    /\ ~flushDeeper
    /\ IF closing \/ l0Count = 0
       THEN
           /\ compState' = "Idle"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushState, flushDeeper,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>
       ELSE
           /\ compState' = "WaitManifest"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushState, flushDeeper,
                  manualState, manualWaiting, manualActive, manifestOwner,
                  closeState, closing
              >>

CompactionEnterManifest ==
    /\ compState = "WaitManifest"
    /\ manifestOwner = "None"
    /\ manifestOwner' = "Compaction"
    /\ compState' = "Committing"
    /\ UNCHANGED <<
           wState, wQueue, immCount, l0Count, flushState, flushDeeper,
           manualState, manualWaiting, manualActive, closeState, closing
       >>

CompactionFinishCommit ==
    /\ compState = "Committing"
    /\ manifestOwner = "Compaction"
    /\ LET newL0 == IF l0Count > 0 THEN l0Count - 1 ELSE 0 IN
        /\ manifestOwner' = "None"
        /\ l0Count' = newL0
        /\ compState' = NextCompAfterSchedule("Idle", manualActive, manualWaiting, newL0, closing)
        /\ flushState' = NextFlushAfterSchedule(flushState, immCount, closing)
        /\ wState' = [w \in Writers |-> IF wState[w] = "Stalled" THEN "Queued" ELSE wState[w]]
    /\ UNCHANGED <<
           wQueue, immCount, flushDeeper,
           manualState, manualWaiting, manualActive, closeState, closing
       >>

(* ==================== MANUAL COMPACTION (CompactRange) ==================== *)

ManualStart ==
    /\ manualState = "Idle"
    /\ manualState' = "Waiting"
    /\ manualWaiting' = manualWaiting + 1
    /\ UNCHANGED <<
           wState, wQueue, immCount, l0Count, flushState, flushDeeper, compState,
           manualActive, manifestOwner, closeState, closing
       >>

ManualAcquireActive ==
    /\ manualState = "Waiting"
    /\ ~HasActiveCompaction
    /\ manualWaiting' = manualWaiting - 1
    /\ manualActive' = TRUE
    /\ manualState' = "WaitDeeper"
    /\ UNCHANGED <<
           wState, wQueue, immCount, l0Count, flushState, flushDeeper, compState,
           manifestOwner, closeState, closing
       >>

ManualPassDeeper ==
    /\ manualState = "WaitDeeper"
    /\ ~flushDeeper
    /\ IF closing \/ l0Count = 0
       THEN
           /\ manualActive' = FALSE
           /\ manualState' = "Done"
           /\ compState' = NextCompAfterSchedule(compState, FALSE, manualWaiting, l0Count, closing)
           /\ flushState' = NextFlushAfterSchedule(flushState, immCount, closing)
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushDeeper,
                  manualWaiting, manifestOwner, closeState, closing
              >>
       ELSE
           /\ manualState' = "WaitManifest"
           /\ UNCHANGED <<
                  wState, wQueue, immCount, l0Count, flushState, flushDeeper, compState,
                  manualWaiting, manualActive, manifestOwner, closeState, closing
              >>

ManualEnterManifest ==
    /\ manualState = "WaitManifest"
    /\ manifestOwner = "None"
    /\ manifestOwner' = "Manual"
    /\ manualState' = "Committing"
    /\ UNCHANGED <<
           wState, wQueue, immCount, l0Count, flushState, flushDeeper, compState,
           manualWaiting, manualActive, closeState, closing
       >>

ManualFinishCommit ==
    /\ manualState = "Committing"
    /\ manifestOwner = "Manual"
    /\ LET newL0 == IF l0Count > 0 THEN l0Count - 1 ELSE 0 IN
        /\ manifestOwner' = "None"
        /\ l0Count' = newL0
        /\ manualActive' = FALSE
        /\ manualState' = "Done"
        /\ compState' = NextCompAfterSchedule(compState, FALSE, manualWaiting, newL0, closing)
        /\ flushState' = NextFlushAfterSchedule(flushState, immCount, closing)
        /\ wState' = [w \in Writers |-> IF wState[w] = "Stalled" THEN "Queued" ELSE wState[w]]
    /\ UNCHANGED <<
           wQueue, immCount, flushDeeper, manualWaiting, closeState, closing
       >>

(* ==================== CLOSE LIFECYCLE ==================== *)

CloseStart ==
    /\ closeState = "Idle"
    /\ closing' = TRUE
    /\ closeState' = "Closing"
    /\ wState' = IF InjectDeadlockCloseBug
                 THEN wState
                 ELSE [w \in Writers |-> IF wState[w] = "Stalled" THEN "Queued" ELSE wState[w]]
    /\ UNCHANGED <<
           wQueue, immCount, l0Count, flushState, flushDeeper, compState,
           manualState, manualWaiting, manualActive, manifestOwner
       >>

CloseFinish ==
    /\ closeState = "Closing"
    /\ ~HasScheduledBackgroundWork
    /\ IF InjectDeadlockCloseBug
       THEN \A w \in Writers : wState[w] \in {"Idle", "Done"}
       ELSE TRUE
    /\ closeState' = "Done"
    /\ UNCHANGED <<
           wState, wQueue, immCount, l0Count, flushState, flushDeeper, compState,
           manualState, manualWaiting, manualActive, manifestOwner, closing
       >>

AllTerminal ==
    /\ \A w \in Writers : wState[w] = "Done"
    /\ manualState = "Done"
    /\ closeState = "Done"
    /\ ~HasScheduledBackgroundWork

StutterAtTerminal ==
    AllTerminal /\ UNCHANGED vars

Next ==
    \/ \E w \in Writers : WriterEnqueue(w)
    \/ WriterLeaderRun
    \/ FlushBeginBuild
    \/ FlushAcquireManifest(FALSE)
    \/ FlushAcquireManifest(TRUE)
    \/ FlushEnterManifest
    \/ FlushFinishCommit
    \/ CompactionBegin
    \/ CompactionPassDeeper
    \/ CompactionEnterManifest
    \/ CompactionFinishCommit
    \/ ManualStart
    \/ ManualAcquireActive
    \/ ManualPassDeeper
    \/ ManualEnterManifest
    \/ ManualFinishCommit
    \/ CloseStart
    \/ CloseFinish
    \/ StutterAtTerminal

Fairness ==
    /\ WF_vars(WriterLeaderRun)
    /\ WF_vars(FlushBeginBuild)
    /\ WF_vars(FlushAcquireManifest(FALSE))
    /\ WF_vars(FlushAcquireManifest(TRUE))
    /\ WF_vars(FlushEnterManifest)
    /\ WF_vars(FlushFinishCommit)
    /\ WF_vars(CompactionBegin)
    /\ WF_vars(CompactionPassDeeper)
    /\ WF_vars(CompactionEnterManifest)
    /\ WF_vars(CompactionFinishCommit)
    /\ WF_vars(ManualAcquireActive)
    /\ WF_vars(ManualPassDeeper)
    /\ WF_vars(ManualEnterManifest)
    /\ WF_vars(ManualFinishCommit)
    /\ WF_vars(CloseFinish)

Spec == Init /\ [][Next]_vars /\ Fairness

(* ==================== SAFETY INVARIANTS ==================== *)

Inv_SingleCompaction ==
    ~(compState /= "Idle" /\ manualActive)

Inv_NoDeeperFlushCompactionOverlap ==
    ~(flushDeeper /\ (compState \in {"WaitManifest", "Committing"} \/
                      manualState \in {"WaitManifest", "Committing"}))

Inv_ManifestOwnership ==
    /\ (manifestOwner = "Flush" => flushState = "Committing")
    /\ (manifestOwner = "Compaction" => compState = "Committing")
    /\ (manifestOwner = "Manual" => manualState = "Committing")

Inv_Bounds ==
    /\ immCount <= MaxImm
    /\ manualWaiting <= 1

(* ==================== TEMPORAL LIVENESS PROPERTIES ==================== *)

Prop_WritersEventuallyFinish ==
    \A w \in Writers : [](wState[w] = "Queued" => <>(wState[w] = "Done"))

Prop_ManualEventuallyFinishes ==
    [](manualState = "Waiting" => <>(manualState = "Done"))

Prop_CloseEventuallyCompletes ==
    [](closeState = "Closing" => <>(closeState = "Done"))

=============================================================================
