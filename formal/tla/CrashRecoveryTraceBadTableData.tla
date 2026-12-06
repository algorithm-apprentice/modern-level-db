---------------------------- MODULE TraceData ----------------------------
(* Negative self-test trace: opens a new SSTable, syncs MANIFEST-000001 and
 * its directory entry, then opens a second SSTable WITHOUT syncing its bytes
 * or directory entry before RENAME_CURRENT. TLC MUST reject with
 * TABLE_NOT_DURABLE_BEFORE_CURRENT_RENAME. *)
Trace == <<
    [op |-> "OPEN", path |-> "MANIFEST-000001", kind |-> "MAN", num |-> 1, manTarget |-> 0, manName |-> ""],
    [op |-> "SYNC_FILE", path |-> "MANIFEST-000001", kind |-> "MAN", num |-> 1, manTarget |-> 0, manName |-> ""],
    [op |-> "SYNC_DIR", path |-> "db", kind |-> "DIR", num |-> 0, manTarget |-> 0, manName |-> ""],
    [op |-> "OPEN", path |-> "000002.ldb", kind |-> "TBL", num |-> 2, manTarget |-> 0, manName |-> ""],
    [op |-> "OPEN", path |-> "000001.dbtmp", kind |-> "TMP", num |-> 1, manTarget |-> 1, manName |-> "MANIFEST-000001"],
    [op |-> "SYNC_FILE", path |-> "000001.dbtmp", kind |-> "TMP", num |-> 1, manTarget |-> 1, manName |-> "MANIFEST-000001"],
    [op |-> "RENAME_CURRENT", path |-> "000001.dbtmp", kind |-> "TMP", num |-> 1, manTarget |-> 1, manName |-> "MANIFEST-000001"],
    [op |-> "SYNC_DIR", path |-> "db", kind |-> "DIR", num |-> 0, manTarget |-> 0, manName |-> ""]
>>
=============================================================================
