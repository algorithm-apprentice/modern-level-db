------------------------ MODULE CrashRecoveryTrace ------------------------
(*
 * TLA+ trace-validation specification for Modern LevelDB's real C++ engine.
 *
 * Consumes an execution trace emitted by `formal/tla/trace_emitter.cc`
 * (running the real `DatabaseEngine` through Open, sync Write, memtable
 * rotations, SSTable flushes, MANIFEST rotations, L0 compaction rewrite,
 * RemoveObsoleteFiles, and simulated power-loss recovery) and proves via TLC
 * that EVERY real C++ filesystem operation obeys the two-plane POSIX
 * durability barriers formalized in `CrashRecovery.tla`:
 *   1. Temp file bytes MUST be fsynced before RenameFile(tmp, CURRENT).
 *   2. Target MANIFEST bytes AND directory entry MUST be durable before
 *      RenameFile(tmp, CURRENT).
 *   3. Every newly created SSTable MUST have synced bytes AND a synced
 *      directory entry before any MANIFEST Sync can publish it.
 *   4. RemoveFile NEVER unlinks CURRENT or the active live/durable MANIFEST.
 *   5. Every event in the real C++ engine trace is consumed to completion.
 *)
EXTENDS Naturals, Sequences, FiniteSets, TLC, TraceData

VARIABLES
    pc,               \* Current trace index in 1 .. Len(Trace) + 1
    liveDir,          \* Live directory entries (file names)
    durableDir,       \* Durable directory entries (persisted by SyncDirectory)
    syncedFiles,      \* Files whose latest written bytes have been fsynced
    tempTarget,       \* [tmpName -> manifestNum] for CURRENT temp files
    liveCurrent,      \* Manifest number referenced by live CURRENT (0 if none)
    durableCurrent,   \* Manifest number referenced by durable CURRENT (0 if none)
    durableManifests, \* Set of manifest numbers whose bytes are fsynced
    pendingTables,    \* SSTable filenames opened and not yet both synced & dir-synced
    removedFiles,     \* Set of removed file names
    violation         \* String diagnostic if any barrier precondition is violated

vars == <<
    pc, liveDir, durableDir, syncedFiles, tempTarget,
    liveCurrent, durableCurrent, durableManifests, pendingTables,
    removedFiles, violation
>>

Init ==
    /\ pc = 1
    /\ liveDir = {}
    /\ durableDir = {}
    /\ syncedFiles = {}
    /\ tempTarget = [x \in {} |-> 0]
    /\ liveCurrent = 0
    /\ durableCurrent = 0
    /\ durableManifests = {}
    /\ pendingTables = {}
    /\ removedFiles = {}
    /\ violation = "NONE"

StepOpen(ev) ==
    /\ liveDir' = liveDir \cup {ev.path}
    /\ syncedFiles' = syncedFiles \ {ev.path}
    /\ pendingTables' = IF ev.kind = "TBL"
                        THEN pendingTables \cup {ev.path}
                        ELSE pendingTables
    /\ tempTarget' = IF ev.kind = "TMP" /\ ev.manTarget > 0
                     THEN tempTarget @@ (ev.path :> ev.manTarget)
                     ELSE tempTarget
    /\ UNCHANGED <<durableDir, liveCurrent, durableCurrent, durableManifests, removedFiles, violation>>

StepSyncFile(ev) ==
    /\ syncedFiles' = syncedFiles \cup {ev.path}
    /\ durableManifests' = IF ev.kind = "MAN"
                           THEN durableManifests \cup {ev.num}
                           ELSE durableManifests
    (* When a MANIFEST is synced, every newly written SSTable (if any) must already
     * have both synced bytes and a durably synced directory entry. *)
    /\ IF ev.kind = "MAN" /\ \E t \in pendingTables : (t \notin syncedFiles \/ t \notin durableDir)
       THEN violation' = "TABLE_NOT_DURABLE_BEFORE_MANIFEST_SYNC"
       ELSE UNCHANGED violation
    /\ pendingTables' = IF ev.kind = "TBL" /\ ev.path \in durableDir
                        THEN pendingTables \ {ev.path}
                        ELSE pendingTables
    /\ tempTarget' = IF ev.kind = "TMP" /\ ev.manTarget > 0
                     THEN tempTarget @@ (ev.path :> ev.manTarget)
                     ELSE tempTarget
    /\ UNCHANGED <<liveDir, durableDir, liveCurrent, durableCurrent, removedFiles>>

StepRenameCurrent(ev) ==
    /\ LET
           src == ev.path
           targetMan == IF src \in DOMAIN tempTarget THEN tempTarget[src] ELSE ev.manTarget
           targetManName == ev.manName
       IN
        /\ IF src \notin syncedFiles
           THEN violation' = "TEMP_NOT_SYNCED_BEFORE_CURRENT_RENAME"
           ELSE IF targetMan \notin durableManifests
           THEN violation' = "MANIFEST_BYTES_NOT_SYNCED_BEFORE_CURRENT_RENAME"
           ELSE IF targetManName \notin durableDir
           THEN violation' = "MANIFEST_DIR_NOT_SYNCED_BEFORE_CURRENT_RENAME"
           ELSE UNCHANGED violation
        /\ liveDir' = (liveDir \ {src}) \cup {"CURRENT"}
        /\ liveCurrent' = targetMan
    /\ UNCHANGED <<durableDir, syncedFiles, tempTarget, durableCurrent, durableManifests, pendingTables, removedFiles>>

StepSyncDir(ev) ==
    /\ durableDir' = liveDir
    /\ durableCurrent' = liveCurrent
    /\ pendingTables' = { t \in pendingTables : t \notin syncedFiles }
    /\ UNCHANGED <<liveDir, syncedFiles, tempTarget, liveCurrent, durableManifests, removedFiles, violation>>

StepRemove(ev) ==
    /\ IF ev.path = "CURRENT"
       THEN violation' = "CURRENT_UNLINKED"
       ELSE IF ev.kind = "MAN" /\ (ev.num = liveCurrent \/ ev.num = durableCurrent)
       THEN violation' = "ACTIVE_MANIFEST_UNLINKED"
       ELSE UNCHANGED violation
    /\ liveDir' = liveDir \ {ev.path}
    /\ pendingTables' = pendingTables \ {ev.path}
    /\ removedFiles' = removedFiles \cup {ev.path}
    /\ UNCHANGED <<durableDir, syncedFiles, tempTarget, liveCurrent, durableCurrent, durableManifests>>

StepEvent ==
    /\ pc <= Len(Trace)
    /\ LET ev == Trace[pc] IN
        /\ pc' = pc + 1
        /\ CASE ev.op = "OPEN" -> StepOpen(ev)
             [] ev.op = "SYNC_FILE" -> StepSyncFile(ev)
             [] ev.op = "RENAME_CURRENT" -> StepRenameCurrent(ev)
             [] ev.op = "SYNC_DIR" -> StepSyncDir(ev)
             [] ev.op = "REMOVE" -> StepRemove(ev)

Done ==
    /\ pc > Len(Trace)
    /\ UNCHANGED vars

Next == StepEvent \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(StepEvent)

(* ==================== TRACE VALIDATION INVARIANTS ==================== *)

Inv_NoBarrierViolation == violation = "NONE"

Inv_DurableCurrentValid ==
    durableCurrent /= 0 =>
        /\ durableCurrent \in durableManifests
        /\ "CURRENT" \in durableDir

(* Every step in the real C++ engine trace MUST be consumed to completion. *)
Prop_TraceConsumed == <>(pc > Len(Trace))

=============================================================================
