--------------------------- MODULE CrashRecovery ---------------------------
(*
 * TLA+ formal specification of Modern LevelDB's POSIX crash-consistency
 * protocol across WAL writes, memtable rotation, SSTable flush, compaction
 * rewrite, MANIFEST append & rotation, atomic CURRENT replacement,
 * obsolete-file GC, uncertain metadata failures, and crash recovery.
 *
 * Models the exact two-plane filesystem semantics of:
 *   - src/metadata/version_set.cc (Write, CreateManifest, InstallCurrent,
 *     PublishPreparedEdit, Recover)
 *   - src/engine/database_write.cc (SwitchMemTable, PrepareRotation, CommitWrite)
 *   - src/engine/database_background.cc (FlushImmutable, RewriteCompaction,
 *     RemoveObsoleteFiles, CollectObsoleteFiles, KeepFile)
 *   - src/engine/recovery.cc (PrepareLogsForReplay, ValidateReferencedTableFiles)
 *   - tests/support/crash_file_system.h (live vs durable bytes & directory names)
 *)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS
    MaxWrites,           \* Upper bound on distinct logical writes (e.g., 3)
    MaxFileNum,          \* Upper bound on allocated file numbers (e.g., 8)
    InjectSkipDirSync,   \* FALSE for real protocol; TRUE injects missing SyncDirectory before CURRENT rename
    InjectGcOnStickyErr  \* FALSE for real protocol; TRUE injects GC ignoring sticky_error_

ASSUME MaxWrites \in Nat /\ MaxWrites >= 1
ASSUME MaxFileNum \in Nat /\ MaxFileNum >= 5
ASSUME InjectSkipDirSync \in BOOLEAN
ASSUME InjectGcOnStickyErr \in BOOLEAN

VARIABLES
    (* --- Two-plane POSIX filesystem state --- *)
    liveWal,          \* [walNum -> SUBSET Writes]: writes appended to WAL (may be unsynced)
    durableWal,       \* [walNum -> SUBSET Writes]: fsynced writes in WAL
    liveDir,          \* SUBSET FileNames: live directory entries (created, not yet dir-synced)
    durableDir,       \* SUBSET FileNames: durable directory entries surviving power loss

    liveTables,       \* [tblNum -> SUBSET Writes]: SSTables created (unsynced bytes)
    durableTables,    \* [tblNum -> SUBSET Writes]: fsynced SSTables

    liveManifests,    \* [manNum -> [tables: SUBSET Nat, logNum: Nat]]: unsynced MANIFEST content
    durableManifests, \* [manNum -> [tables: SUBSET Nat, logNum: Nat]]: fsynced MANIFEST content

    liveCurrent,      \* Nat: manifest number named by CURRENT (unsynced rename)
    durableCurrent,   \* Nat: manifest number named by durable CURRENT

    (* --- In-memory DatabaseEngine / VersionSet state --- *)
    nextFileNum,      \* Next file number to allocate
    activeLog,        \* Current active WAL number
    manifestLogNum,   \* Published VersionSet::log_number_
    manifestNum,      \* Published VersionSet::manifest_file_number_
    liveVersionTbls,  \* Current Version's SSTable numbers
    pinnedVersions,   \* Set of older pinned Version table sets (e.g., active readers/snapshots)
    pendingOutputs,   \* DatabaseEngine::pending_outputs_
    pendingManifest,  \* VersionSet::pending_manifest_number_ (0 = none)
    stickyError,      \* DatabaseEngine::sticky_error_ (forbids GC on uncertain metadata failure)

    (* --- Memtable / Immutable queue --- *)
    mutableWrites,    \* Writes in active mutable memtable (in activeLog)
    immQueue,         \* Sequence of [writes: SUBSET Writes, nextLog: Nat]

    (* --- Pending in-flight background flush/manifest state --- *)
    flushing,

    (* --- Verification oracle --- *)
    nextWriteId,      \* Next write ID in 1..MaxWrites
    ackedWrites,      \* Set of sync=true writes acknowledged to clients
    crashed           \* Whether a crash+recovery has occurred

vars == <<
    liveWal, durableWal, liveDir, durableDir,
    liveTables, durableTables, liveManifests, durableManifests,
    liveCurrent, durableCurrent,
    nextFileNum, activeLog, manifestLogNum, manifestNum,
    liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
    mutableWrites, immQueue, flushing,
    nextWriteId, ackedWrites, crashed
>>

WalTag(n) == <<"WAL", n>>
TblTag(n) == <<"TBL", n>>
ManTag(n) == <<"MAN", n>>

NoFlush == [
    active |-> FALSE,
    tbl |-> 0,
    writes |-> {},
    nextLog |-> 0,
    syncedTbl |-> FALSE,
    dirSyncedTbl |-> FALSE,
    rotatingMan |-> FALSE,
    newMan |-> 0,
    syncedMan |-> FALSE,
    dirSyncedMan |-> FALSE,
    renamedCur |-> FALSE,
    dirSyncedCur |-> FALSE
]

Init ==
    /\ liveWal = [n \in {2} |-> {}]
    /\ durableWal = [n \in {2} |-> {}]
    /\ liveDir = {ManTag(1), WalTag(2)}
    /\ durableDir = {ManTag(1), WalTag(2)}
    /\ liveTables = [n \in {} |-> {}]
    /\ durableTables = [n \in {} |-> {}]
    /\ liveManifests = [n \in {1} |-> [tables |-> {}, logNum |-> 2]]
    /\ durableManifests = [n \in {1} |-> [tables |-> {}, logNum |-> 2]]
    /\ liveCurrent = 1
    /\ durableCurrent = 1
    /\ nextFileNum = 3
    /\ activeLog = 2
    /\ manifestLogNum = 2
    /\ manifestNum = 1
    /\ liveVersionTbls = {}
    /\ pinnedVersions = {}
    /\ pendingOutputs = {}
    /\ pendingManifest = 0
    /\ stickyError = FALSE
    /\ mutableWrites = {}
    /\ immQueue = <<>>
    /\ flushing = NoFlush
    /\ nextWriteId = 1
    /\ ackedWrites = {}
    /\ crashed = FALSE

(* Helper: durable recovery computation from durable disk state alone. *)
DurableSelectedMan == durableCurrent

DurableManExists ==
    /\ ManTag(DurableSelectedMan) \in durableDir
    /\ DurableSelectedMan \in DOMAIN durableManifests

DurableManState ==
    IF DurableManExists
    THEN durableManifests[DurableSelectedMan]
    ELSE [tables |-> {}, logNum |-> 0]

DurableTablesPresent ==
    \A t \in DurableManState.tables :
        /\ TblTag(t) \in durableDir
        /\ t \in DOMAIN durableTables

RecoveredWrites ==
    LET
        tableWrites == UNION { durableTables[t] : t \in (DurableManState.tables \cap DOMAIN durableTables) }
        replayWals == { n \in DOMAIN durableWal :
                            /\ WalTag(n) \in durableDir
                            /\ n >= DurableManState.logNum }
        walWrites == UNION { durableWal[n] : n \in replayWals }
    IN
        tableWrites \cup walWrites

(* 1. Synchronous write: append to active WAL, Sync(), insert into memtable, ack. *)
SyncWrite ==
    /\ ~crashed
    /\ ~stickyError
    /\ nextWriteId <= MaxWrites
    /\ LET w == nextWriteId IN
        /\ liveWal' = [liveWal EXCEPT ![activeLog] = @ \cup {w}]
        /\ durableWal' = [durableWal EXCEPT ![activeLog] = @ \cup {w}]
        /\ mutableWrites' = mutableWrites \cup {w}
        /\ ackedWrites' = ackedWrites \cup {w}
        /\ nextWriteId' = nextWriteId + 1
    /\ UNCHANGED <<
           liveDir, durableDir, liveTables, durableTables,
           liveManifests, durableManifests, liveCurrent, durableCurrent,
           nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           immQueue, flushing, crashed
       >>

(* 2. SwitchMemTable: allocate new WAL, OpenWritable + SyncDirectory, push old mutable to immQueue. *)
SwitchMemTable ==
    /\ ~crashed
    /\ ~stickyError
    /\ mutableWrites /= {}
    /\ Len(immQueue) < 2
    /\ nextFileNum <= MaxFileNum
    /\ LET newLog == nextFileNum IN
        /\ nextFileNum' = nextFileNum + 1
        /\ liveWal' = liveWal @@ (newLog :> {})
        /\ durableWal' = durableWal @@ (newLog :> {})
        /\ liveDir' = liveDir \cup {WalTag(newLog)}
        /\ durableDir' = liveDir \cup {WalTag(newLog)}
        /\ immQueue' = Append(immQueue, [writes |-> mutableWrites, nextLog |-> newLog])
        /\ mutableWrites' = {}
        /\ activeLog' = newLog
    /\ UNCHANGED <<
           liveTables, durableTables, liveManifests, durableManifests,
           liveCurrent, durableCurrent, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           flushing, nextWriteId, ackedWrites, crashed
       >>

(* 3a. Flush step 1: reserve SSTable file number in pendingOutputs and write unsynced bytes. *)
FlushStartAndWriteTable ==
    /\ ~crashed
    /\ ~stickyError
    /\ ~flushing.active
    /\ Len(immQueue) > 0
    /\ nextFileNum <= MaxFileNum
    /\ LET
           oldest == Head(immQueue)
           tblNum == nextFileNum
       IN
        /\ nextFileNum' = nextFileNum + 1
        /\ pendingOutputs' = pendingOutputs \cup {tblNum}
        /\ liveTables' = liveTables @@ (tblNum :> oldest.writes)
        /\ liveDir' = liveDir \cup {TblTag(tblNum)}
        /\ flushing' = [
               active |-> TRUE,
               tbl |-> tblNum,
               writes |-> oldest.writes,
               nextLog |-> oldest.nextLog,
               syncedTbl |-> FALSE,
               dirSyncedTbl |-> FALSE,
               rotatingMan |-> FALSE,
               newMan |-> 0,
               syncedMan |-> FALSE,
               dirSyncedMan |-> FALSE,
               renamedCur |-> FALSE,
               dirSyncedCur |-> FALSE
           ]
    /\ UNCHANGED <<
           liveWal, durableWal, durableDir, durableTables,
           liveManifests, durableManifests, liveCurrent, durableCurrent,
           activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingManifest, stickyError,
           mutableWrites, immQueue, nextWriteId, ackedWrites, crashed
       >>

(* 3b. Flush step 2: Sync() SSTable bytes + SyncDirectory() so table is durable before MANIFEST names it. *)
FlushSyncTable ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ ~flushing.syncedTbl
    /\ durableTables' = durableTables @@ (flushing.tbl :> flushing.writes)
    /\ durableDir' = liveDir
    /\ flushing' = [flushing EXCEPT !.syncedTbl = TRUE, !.dirSyncedTbl = TRUE]
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, liveTables,
           liveManifests, durableManifests, liveCurrent, durableCurrent,
           nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, nextWriteId, ackedWrites, crashed
       >>

(* 3c-1. LogAndApply (in-place MANIFEST append + Sync, then publish). *)
FlushManifestAppendAndPublish ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ flushing.syncedTbl
    /\ ~flushing.rotatingMan
    /\ LET
           newTbls == liveVersionTbls \cup {flushing.tbl}
           newManRec == [tables |-> newTbls, logNum |-> flushing.nextLog]
       IN
        /\ liveManifests' = [liveManifests EXCEPT ![manifestNum] = newManRec]
        /\ durableManifests' = [durableManifests EXCEPT ![manifestNum] = newManRec]
        /\ pinnedVersions' = pinnedVersions \cup {liveVersionTbls}
        /\ liveVersionTbls' = newTbls
        /\ manifestLogNum' = flushing.nextLog
        /\ pendingOutputs' = pendingOutputs \ {flushing.tbl}
        /\ immQueue' = Tail(immQueue)
        /\ flushing' = NoFlush
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, durableDir,
           liveTables, durableTables, liveCurrent, durableCurrent,
           nextFileNum, activeLog, manifestNum, pendingManifest, stickyError,
           mutableWrites, nextWriteId, ackedWrites, crashed
       >>

(* 3c-2a. LogAndApply (MANIFEST rotation step 1): allocate new MANIFEST, set pendingManifest,
 * write snapshot+edit, Sync() new MANIFEST. *)
FlushManifestRotateCreateAndSync ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ flushing.syncedTbl
    /\ ~flushing.rotatingMan
    /\ nextFileNum <= MaxFileNum
    /\ LET
           newMan == nextFileNum
           newTbls == liveVersionTbls \cup {flushing.tbl}
           newManRec == [tables |-> newTbls, logNum |-> flushing.nextLog]
       IN
        /\ nextFileNum' = nextFileNum + 1
        /\ pendingManifest' = newMan
        /\ liveDir' = liveDir \cup {ManTag(newMan)}
        /\ liveManifests' = liveManifests @@ (newMan :> newManRec)
        /\ durableManifests' = durableManifests @@ (newMan :> newManRec)
        /\ flushing' = [flushing EXCEPT
               !.rotatingMan = TRUE,
               !.newMan = newMan,
               !.syncedMan = TRUE,
               !.dirSyncedMan = FALSE]
    /\ UNCHANGED <<
           liveWal, durableWal, durableDir, liveTables, durableTables,
           liveCurrent, durableCurrent, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, stickyError,
           mutableWrites, immQueue, nextWriteId, ackedWrites, crashed
       >>

(* 3c-2b. LogAndApply (MANIFEST rotation step 2): SyncDirectory() for new MANIFEST entry
 * BEFORE CURRENT can point to it (src/metadata/version_set.cc:622). *)
FlushManifestRotateDirSync ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ flushing.rotatingMan
    /\ flushing.syncedMan
    /\ ~flushing.dirSyncedMan
    /\ ~InjectSkipDirSync
    /\ durableDir' = liveDir
    /\ flushing' = [flushing EXCEPT !.dirSyncedMan = TRUE]
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, liveTables, durableTables,
           liveManifests, durableManifests, liveCurrent, durableCurrent,
           nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, nextWriteId, ackedWrites, crashed
       >>

(* 3c-2c. LogAndApply (MANIFEST rotation step 3): InstallCurrent atomic rename + SyncDirectory. *)
FlushManifestRotateInstallCurrent ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ flushing.rotatingMan
    /\ flushing.syncedMan
    /\ (flushing.dirSyncedMan \/ InjectSkipDirSync)
    /\ ~flushing.renamedCur
    /\ liveCurrent' = flushing.newMan
    /\ durableCurrent' = flushing.newMan
    /\ IF InjectSkipDirSync
       THEN UNCHANGED durableDir
       ELSE durableDir' = liveDir
    /\ flushing' = [flushing EXCEPT !.renamedCur = TRUE, !.dirSyncedCur = TRUE]
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, liveTables, durableTables,
           liveManifests, durableManifests, nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, nextWriteId, ackedWrites, crashed
       >>

(* 3c-2d. LogAndApply (MANIFEST rotation step 4): PublishPreparedEdit in memory. *)
FlushManifestRotatePublish ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ flushing.rotatingMan
    /\ flushing.dirSyncedCur
    /\ pinnedVersions' = pinnedVersions \cup {liveVersionTbls}
    /\ liveVersionTbls' = liveVersionTbls \cup {flushing.tbl}
    /\ manifestNum' = flushing.newMan
    /\ manifestLogNum' = flushing.nextLog
    /\ pendingManifest' = 0
    /\ pendingOutputs' = pendingOutputs \ {flushing.tbl}
    /\ immQueue' = Tail(immQueue)
    /\ flushing' = NoFlush
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, durableDir,
           liveTables, durableTables, liveManifests, durableManifests,
           liveCurrent, durableCurrent, nextFileNum, activeLog, stickyError,
           mutableWrites, nextWriteId, ackedWrites, crashed
       >>

(* 4. Compaction rewrite: compact >= 2 live SSTables into 1 new SSTable, sync + dirSync +
 * LogAndApply, leaving old SSTables eligible for GC only once unpinned. *)
CompactionRewrite ==
    /\ ~crashed
    /\ ~stickyError
    /\ ~flushing.active
    /\ Cardinality(liveVersionTbls) >= 2
    /\ nextFileNum <= MaxFileNum
    /\ LET
           outTbl == nextFileNum
           mergedWrites == UNION { durableTables[t] : t \in liveVersionTbls }
           newTbls == {outTbl}
           newManRec == [tables |-> newTbls, logNum |-> manifestLogNum]
       IN
        /\ nextFileNum' = nextFileNum + 1
        /\ liveTables' = liveTables @@ (outTbl :> mergedWrites)
        /\ durableTables' = durableTables @@ (outTbl :> mergedWrites)
        /\ liveDir' = liveDir \cup {TblTag(outTbl)}
        /\ durableDir' = liveDir \cup {TblTag(outTbl)}
        /\ liveManifests' = [liveManifests EXCEPT ![manifestNum] = newManRec]
        /\ durableManifests' = [durableManifests EXCEPT ![manifestNum] = newManRec]
        /\ pinnedVersions' = pinnedVersions \cup {liveVersionTbls}
        /\ liveVersionTbls' = newTbls
    /\ UNCHANGED <<
           liveWal, durableWal, liveCurrent, durableCurrent,
           activeLog, manifestLogNum, manifestNum,
           pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, flushing, nextWriteId, ackedWrites, crashed
       >>

(* 5. Uncertain metadata I/O failure during flush MANIFEST write:
 * Disk persisted the edit while engine receives an I/O error and records stickyError. *)
UncertainMetadataFailure ==
    /\ ~crashed
    /\ ~stickyError
    /\ flushing.active
    /\ flushing.syncedTbl
    /\ ~flushing.rotatingMan
    /\ LET
           newTbls == liveVersionTbls \cup {flushing.tbl}
           newManRec == [tables |-> newTbls, logNum |-> flushing.nextLog]
       IN
        /\ liveManifests' = [liveManifests EXCEPT ![manifestNum] = newManRec]
        /\ durableManifests' = [durableManifests EXCEPT ![manifestNum] = newManRec]
        /\ stickyError' = TRUE
        /\ pendingOutputs' = pendingOutputs \ {flushing.tbl}
        /\ flushing' = NoFlush
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, durableDir,
           liveTables, durableTables, liveCurrent, durableCurrent,
           nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingManifest,
           mutableWrites, immQueue, nextWriteId, ackedWrites, crashed
       >>

(* 6. Release pinned old reader versions. *)
ReleasePinnedVersion ==
    /\ ~crashed
    /\ pinnedVersions /= {}
    /\ \E v \in pinnedVersions : pinnedVersions' = pinnedVersions \ {v}
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, durableDir,
           liveTables, durableTables, liveManifests, durableManifests,
           liveCurrent, durableCurrent, nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, flushing, nextWriteId, ackedWrites, crashed
       >>

(* 7. RemoveObsoleteFiles: exact CollectObsoleteFiles / KeepFile predicate. *)
RemoveObsoleteFiles ==
    /\ ~crashed
    /\ (~stickyError \/ InjectGcOnStickyErr)
    /\ LET
           liveTblSet == liveVersionTbls
                         \cup (UNION pinnedVersions)
                         \cup pendingOutputs
                         \cup (IF pendingManifest /= 0 THEN {pendingManifest} ELSE {})
           obsoleteWals == { WalTag(n) : n \in { m \in DOMAIN liveWal :
                                 WalTag(m) \in liveDir /\ m < manifestLogNum } }
           obsoleteMans == { ManTag(n) : n \in { m \in DOMAIN liveManifests :
                                 ManTag(m) \in liveDir /\ m < manifestNum /\ m /= pendingManifest } }
           obsoleteTbls == { TblTag(n) : n \in { t \in DOMAIN liveTables :
                                 TblTag(t) \in liveDir /\ t \notin liveTblSet } }
           toRemove == obsoleteWals \cup obsoleteMans \cup obsoleteTbls
       IN
        /\ toRemove /= {}
        /\ liveDir' = liveDir \ toRemove
        /\ durableDir' = durableDir \ toRemove
    /\ UNCHANGED <<
           liveWal, durableWal, liveTables, durableTables,
           liveManifests, durableManifests, liveCurrent, durableCurrent,
           nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, flushing, nextWriteId, ackedWrites, crashed
       >>

(* 8. Instantaneous power-loss crash at ANY state. *)
PowerLossCrash ==
    /\ ~crashed
    /\ crashed' = TRUE
    /\ UNCHANGED <<
           liveWal, durableWal, liveDir, durableDir,
           liveTables, durableTables, liveManifests, durableManifests,
           liveCurrent, durableCurrent, nextFileNum, activeLog, manifestLogNum, manifestNum,
           liveVersionTbls, pinnedVersions, pendingOutputs, pendingManifest, stickyError,
           mutableWrites, immQueue, flushing, nextWriteId, ackedWrites
       >>

Next ==
    \/ SyncWrite
    \/ SwitchMemTable
    \/ FlushStartAndWriteTable
    \/ FlushSyncTable
    \/ FlushManifestAppendAndPublish
    \/ FlushManifestRotateCreateAndSync
    \/ FlushManifestRotateDirSync
    \/ FlushManifestRotateInstallCurrent
    \/ FlushManifestRotatePublish
    \/ CompactionRewrite
    \/ UncertainMetadataFailure
    \/ ReleasePinnedVersion
    \/ RemoveObsoleteFiles
    \/ PowerLossCrash
    \/ (crashed /\ UNCHANGED vars)

Spec == Init /\ [][Next]_vars

(* ==================== SAFETY INVARIANTS ==================== *)

Inv_NoMissingManifest == DurableManExists

Inv_NoDanglingTableReference == DurableTablesPresent

Inv_NoAckedWriteLoss == ackedWrites \subseteq RecoveredWrites

Inv_LiveTablesNeverUnlinked ==
    \A t \in (liveVersionTbls \cup (UNION pinnedVersions) \cup pendingOutputs) :
        TblTag(t) \in liveDir

=============================================================================
