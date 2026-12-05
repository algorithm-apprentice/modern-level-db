---------------------------- MODULE TraceData ----------------------------
(* Negative self-test trace: omits SYNC_DIR between MANIFEST-000001 sync and
 * RENAME_CURRENT, which TLC MUST reject with MANIFEST_DIR_NOT_SYNCED_BEFORE_CURRENT_RENAME. *)
Trace == <<
    [op |-> "OPEN", path |-> "MANIFEST-000001", kind |-> "MAN", num |-> 1, manTarget |-> 0, manName |-> ""],
    [op |-> "SYNC_FILE", path |-> "MANIFEST-000001", kind |-> "MAN", num |-> 1, manTarget |-> 0, manName |-> ""],
    [op |-> "OPEN", path |-> "000001.dbtmp", kind |-> "TMP", num |-> 1, manTarget |-> 1, manName |-> "MANIFEST-000001"],
    [op |-> "SYNC_FILE", path |-> "000001.dbtmp", kind |-> "TMP", num |-> 1, manTarget |-> 1, manName |-> "MANIFEST-000001"],
    [op |-> "RENAME_CURRENT", path |-> "000001.dbtmp", kind |-> "TMP", num |-> 1, manTarget |-> 1, manName |-> "MANIFEST-000001"],
    [op |-> "SYNC_DIR", path |-> "db", kind |-> "DIR", num |-> 0, manTarget |-> 0, manName |-> ""]
>>
=============================================================================
