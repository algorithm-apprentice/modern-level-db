#!/usr/bin/env python3
"""Validate Modern LevelDB's 8-layer module dependency DAG."""

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys


INCLUDE_RE = re.compile(r'^\s*#include\s+"([^"]+)"')
FRIEND_CLASS_RE = re.compile(r'^\s*friend\s+(?:class|struct)\s+([A-Za-z_][A-Za-z0-9_]*)\s*;')
TYPE_DEF_RE = re.compile(
    r'^\s*(?:class|struct)\s+(?:alignas\([^)]*\)\s+)?([A-Za-z_][A-Za-z0-9_]*)(?:\s+final)?\s*(?::[^{;]+)?\{'
)

PUBLIC_PLATFORM_HEADERS = {
    "background_executor.h",
    "clock.h",
    "file_system.h",
}

PUBLIC_BLOCK_CACHE_HEADERS = {
    "block_cache.h",
}

ALLOWED_EDGES = {
    "pub:base": {"pub:base"},
    "pub:platform": {"pub:platform", "pub:base"},
    "pub:block_cache": {"pub:block_cache", "pub:base"},
    "pub:api": {"pub:api", "pub:base"},
    "base": {"base", "pub:base"},
    "cache": {"cache", "base", "pub:base"},
    "platform": {"platform", "base", "pub:base", "pub:platform"},
    "format": {"format", "base", "pub:base"},
    "wal": {"wal", "format", "platform", "base", "pub:base", "pub:platform"},
    "memory": {"memory", "format", "base", "pub:base"},
    "table": {
        "table",
        "cache",
        "format",
        "platform",
        "base",
        "pub:base",
        "pub:platform",
        "pub:block_cache",
    },
    "metadata": {
        "metadata",
        "wal",
        "format",
        "platform",
        "base",
        "pub:base",
        "pub:platform",
    },
    "engine": {
        "engine",
        "metadata",
        "table",
        "wal",
        "memory",
        "format",
        "cache",
        "platform",
        "base",
        "pub:base",
        "pub:platform",
        "pub:block_cache",
    },
    "diagnostics": {
        "diagnostics",
        "metadata",
        "table",
        "wal",
        "format",
        "platform",
        "base",
        "pub:base",
        "pub:platform",
    },
    "api": {
        "api",
        "engine",
        "table",
        "format",
        "base",
        "pub:base",
        "pub:platform",
        "pub:block_cache",
        "pub:api",
    },
}


@dataclass(frozen=True, order=True)
class Finding:
    path: str
    line: int
    message: str

    def render(self):
        return f"{self.path}:{self.line}: {self.message}"


def classify_public_header(parts):
    if len(parts) >= 2 and parts[0] == "base":
        return "pub:base"
    name = parts[0]
    if name in PUBLIC_PLATFORM_HEADERS:
        return "pub:platform"
    if name in PUBLIC_BLOCK_CACHE_HEADERS:
        return "pub:block_cache"
    return "pub:api"


def classify_source_file(relative_path):
    parts = relative_path.parts
    if parts[0] == "include" and len(parts) >= 3 and parts[1] == "modern_leveldb":
        return classify_public_header(parts[2:])
    if parts[0] == "src" and len(parts) >= 3:
        return parts[1]
    return None


def classify_include(include_path):
    parts = Path(include_path).parts
    if not parts:
        return None
    if parts[0] == "modern_leveldb" and len(parts) >= 2:
        return classify_public_header(parts[1:])
    return parts[0]


def iter_source_files(root):
    files = []
    for base_name in ("include", "src"):
        base_dir = root / base_name
        if not base_dir.is_dir():
            continue
        for path in sorted(base_dir.rglob("*")):
            if path.is_file() and path.suffix in (".h", ".cc"):
                files.append(path)
    return files


def strip_comments(text):
    result = []
    in_block = False
    for line in text.splitlines():
        output = []
        index = 0
        length = len(line)
        while index < length:
            if in_block:
                end = line.find("*/", index)
                if end == -1:
                    break
                in_block = False
                index = end + 2
                continue
            if line[index : index + 2] == "//":
                break
            if line[index : index + 2] == "/*":
                in_block = True
                index += 2
                continue
            output.append(line[index])
            index += 1
        result.append("".join(output))
    return result


def check_repository(root):
    root = Path(root).resolve()
    findings = []
    files = iter_source_files(root)

    parsed_files = []
    symbol_modules = {}
    for path in files:
        relative = path.relative_to(root)
        module = classify_source_file(relative)
        if module is None:
            findings.append(
                Finding(relative.as_posix(), 1, "source file is outside classified architecture layers")
            )
            continue
        if module not in ALLOWED_EDGES:
            findings.append(Finding(relative.as_posix(), 1, f"unknown architecture module: {module}"))
            continue
        text = path.read_text(encoding="utf-8")
        cleaned_lines = strip_comments(text)
        parsed_files.append((relative.as_posix(), module, cleaned_lines))
        for line in cleaned_lines:
            match = TYPE_DEF_RE.match(line)
            if match:
                symbol_modules.setdefault(match.group(1), set()).add(module)

    for rel_path, module, cleaned_lines in parsed_files:
        allowed = ALLOWED_EDGES[module]
        for line_no, line in enumerate(cleaned_lines, 1):
            inc_match = INCLUDE_RE.match(line)
            if inc_match:
                target = classify_include(inc_match.group(1))
                if target not in allowed:
                    findings.append(
                        Finding(
                            rel_path,
                            line_no,
                            f"forbidden layer include from '{module}' to '{target}' "
                            f'("{inc_match.group(1)}")',
                        )
                    )
                continue

            friend_match = FRIEND_CLASS_RE.match(line)
            if friend_match:
                symbol = friend_match.group(1)
                owner_modules = symbol_modules.get(symbol)
                if owner_modules and owner_modules.isdisjoint(allowed):
                    target_list = ", ".join(sorted(owner_modules))
                    findings.append(
                        Finding(
                            rel_path,
                            line_no,
                            f"forbidden upward friend from '{module}' to '{symbol}' "
                            f"(defined in {target_list})",
                        )
                    )

    return sorted(findings)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="Repository root directory",
    )
    args = parser.parse_args(argv)
    findings = check_repository(args.root)
    if findings:
        for finding in findings:
            print(finding.render(), file=sys.stderr)
        print(f"Layer DAG validation failed with {len(findings)} finding(s).", file=sys.stderr)
        return 1
    print("Layer DAG validation passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
