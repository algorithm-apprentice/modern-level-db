# Storage Diagnostics

[User reference](README.md)

`modern_leveldb_tool` inspects canonical WAL, MANIFEST, and SSTable files
(`dump`) and summarizes closed database directories (`summary`) without opening
a database through the public engine.

## Build the tool

Use the platform build in [Getting started](getting-started.md). Top-level
admitted Linux/macOS/Windows builds enable tools by default; set
`MODERN_LEVELDB_BUILD_TOOLS=OFF` to omit them.

| Platform | Typical executable |
|---|---|
| Linux/macOS Debug preset | `build/dev-debug/tools/modern_leveldb_tool` |
| Windows Debug preset | `build\windows-debug\tools\modern_leveldb_tool.exe` |

## Commands

```text
modern_leveldb_tool --help
modern_leveldb_tool dump FILE...
modern_leveldb_tool summary DIR...
```

Unknown commands/options or missing target paths print usage to stderr and exit
with status 2. `--help` prints usage to stdout and exits with status 0. `dump`
and `summary` return status 1 after an input or output failure. Input errors
are reported while later targets continue; an output failure stops the command.

`summary DIR...` reads `CURRENT`, replays the active `MANIFEST` offline
(without acquiring `LOCK` or requiring custom comparator plugins), prints
per-level live file counts and bytes, and cross-checks live table numbers
against on-disk `.ldb` files to report `missing_tables` and `orphan_tables`
([ADR-0102](../adr/0102-offline-summary-expanded-verification-and-multicore-benchmarks.md)).

## Safety boundary

Use the tool only with:

- files from a closed database;
- stable test fixtures;
- a consistent offline copy.

Do not redirect stdout onto an input file or any database file. The tool is
read-only by design, but shell redirection can still overwrite data before the
tool reads it.

Diagnostic output may contain sensitive application keys and values. Treat it
as application data, not harmless logs.

## Output contract

The version-1 escaped text schema:

- identifies the input file or directory;
- preserves binary keys/values through escaping;
- reports corruption and trailing/truncated input explicitly;
- is intended for inspection and test evidence.

`summary DIR...` assumes canonical database filenames (`*.ldb`, `*.log`,
`MANIFEST-*`, `CURRENT`) refer to regular files rather than subdirectories or
broken symlinks.

It is not a backup, restore, repair, migration, or stable machine API. There
is no JSON mode, recursion, key filter, output-file option, comparator plugin,
or repair behavior.

Windows uses a wide command entry point and exact ASCII/LF output bytes through
checked native handles. It does not route database paths through the ANSI code
page or text-mode CRLF translation. Windows SSTable decoding can use a
read-only file mapping and can therefore terminate on an in-page storage
fault. The POSIX diagnostic deliberately uses copied reads and reports typed
read errors.
