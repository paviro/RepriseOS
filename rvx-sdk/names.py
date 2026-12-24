# SPDX-License-Identifier: GPL-3.0-only
"""List Apple firmware values that code writes as numbers.

Reads the generated header and scans source files for:

- a literal whose value a header name already carries (ADDR_, SITE_, RES_,
  bases, registers and other constants of 0x1000000 and up);
- an unnamed hex literal inside the OSOS image, IRAM, MMIO or the RES_ range,
  outside table rows of three or more hex literals;
- in C, assembly and .inc files, a numeric offset in RV_FIELD, RV_METHOD,
  osos_method, `vtable[n / 4]` or a byte pointer plus a hex number.

RepriseOS/repriseos and RepriseOS/eapp-sdk copy this file next to the header.

    python3 names.py --header osos-2.0.5.h [--allow FILE] [--warn] PATH...

An allow file lists one path glob or one value per line; `#` starts a comment.
A comment containing `raw:` and a reason exempts its line. TOML lines with an
`expected =` key are exempt. Files named `osos-*` are skipped. `--warn`
prints the same list and exits 0.
"""

import argparse
import fnmatch
import re
import sys
from pathlib import Path

SUFFIXES = {
    ".c",
    ".h",
    ".S",
    ".s",
    ".inc",
    ".py",
    ".rs",
    ".toml",
    ".json",
    ".ld",
    ".lds",
    ".mk",
    ".sh",
}
SKIP_DIRS = {".git", "build", "node_modules", "target", "__pycache__"}
DEFINE = re.compile(r"^#define\s+(\w+)\s+(0[xX][0-9a-fA-F]+|\d+)[uU]?\s*$", re.M)
# C suffixes in either order, and Rust type suffixes with or without `_`.
SUFFIX = r"(?:[uU]?[lL]{0,2}[uU]?|_?[ui](?:8|16|32|64|128|size))"
LITERAL = re.compile(
    rf"(?<![\w.])(?:0[xX]([0-9a-fA-F][0-9a-fA-F_]*?){SUFFIX}(?!\w)"
    rf"|([1-9][0-9_]{{7,}}?){SUFFIX}(?![\w.]))"
)
MARKER = re.compile(r"(?:/[/*]|#|;|--)\s*raw:\s*\S")
EXPECTED = re.compile(r"(?:^|[{,])\s*expected\s*=")
NUMBER = r"(?:0[xX][0-9a-fA-F]+|0|[1-9][0-9]*)[uU]?[lL]{0,2}[uU]?"
ACCESSORS = re.compile(r"\b(RV_FIELD|RV_METHOD|osos_method)\s*\(")
VTABLE_SLOT = re.compile(rf"\b(?:\w+_)?vtable\s*\[\s*({NUMBER})\s*/\s*4\s*\]")
BYTE_CAST = r"\(\s*(?:const\s+)?(?:unsigned\s+char|u?int8_t|char)\s*\*\s*\)"
BYTE_POINTER = re.compile(
    rf"(?:{BYTE_CAST}\s*&?\w+(?:(?:->|\.)\w+)*|{BYTE_CAST}\s*\([^()]*\)"
    rf"|\(\s*{BYTE_CAST}\s*&?\w+(?:(?:->|\.)\w+)*\s*\))\s*\+\s*(0[xX][0-9a-fA-F]+)"
)
C_SUFFIXES = {".c", ".h", ".S", ".s", ".inc"}
MIN_NAMED = 0x1000000
TABLE_ROW = 3
# The S5L8702 peripherals end below 0x3d000000; a header MMIO_END wins.
MMIO_END = 0x3D000000


def read_header(path):
    """Map each value of 0x1000000 and up to its names, and find the ranges."""
    defines = {
        name: int(value, 0) for name, value in DEFINE.findall(Path(path).read_text())
    }
    if not defines:
        raise SystemExit(f"{path}: no #define values")
    by_value = {}
    for name, value in defines.items():
        # A single bit is a flag in most code; only a base keeps its name there.
        single_bit = value & (value - 1) == 0
        if value >= MIN_NAMED and (not single_bit or name.endswith("_BASE")):
            by_value.setdefault(value, []).append(name)
    ranges = []
    for label, start, end in (
        ("the OSOS image", "OSOS_RUNTIME_BASE", "OSOS_NATIVE_HEAP_BASE"),
        ("IRAM", "IRAM_BASE", "IRAM_END"),
    ):
        if start in defines and end in defines:
            ranges.append((label, defines[start], defines[end]))
    if "MMIO_BASE" in defines:
        end = defines.get("MMIO_END", MMIO_END)
        ranges.append(("MMIO", defines["MMIO_BASE"], end))
    # Resource ids share one upper half; RES_ names below it are indexes.
    banks = {
        v >> 16 for n, v in defines.items() if n.startswith("RES_") and v >= MIN_NAMED
    }
    for bank in sorted(banks):
        ranges.append(("the RES_ range", bank << 16, (bank + 1) << 16))
    return by_value, ranges


def read_allow(path):
    """Path globs relative to the allow file's directory, and allowed values."""
    globs, values = [], set()
    base = Path(path).resolve().parent if path else Path.cwd()
    if path:
        for line in Path(path).read_text().splitlines():
            entry = line.split("#", 1)[0].strip()
            if not entry:
                continue
            if re.fullmatch(NUMBER, entry):
                values.add(number(entry))
            else:
                globs.append(entry.removeprefix("./").rstrip("/"))
    return base, globs, values


def allowed(path, base, globs):
    try:
        text = path.resolve().relative_to(base).as_posix()
    except ValueError:
        return False
    return any(
        fnmatch.fnmatch(text, glob) or fnmatch.fnmatch(text, glob + "/*")
        for glob in globs
    )


def number(text):
    return int(text.rstrip("uUlL"), 0)


def sources(paths, base, globs):
    for root in paths:
        root = Path(root)
        files = [root] if root.is_file() else sorted(root.rglob("*"))
        for path in files:
            if not path.is_file() or path.name.startswith("osos-"):
                continue
            if path != root and SKIP_DIRS & set(path.relative_to(root).parts[:-1]):
                continue
            if path.suffix not in SUFFIXES and path.name != "Makefile":
                continue
            if allowed(path, base, globs):
                continue
            yield path


def arguments(text, start):
    """(position, text) of each top-level argument of the call opening at `start`.

    Strings, character literals and comments are skipped.
    """
    depth, current, found, quote = 0, [], [], None
    begin = index = start
    while index < len(text):
        char = text[index]
        if quote:
            if char == "\\":
                current.append(text[index : index + 2])
                index += 2
                continue
            if char == quote:
                quote = None
        elif text.startswith("//", index):
            end = text.find("\n", index)
            if end < 0:
                return None
            current.append(" " * (end - index))
            index = end
            continue
        elif text.startswith("/*", index):
            end = text.find("*/", index + 2)
            if end < 0:
                return None
            current.append(" " * (end + 2 - index))
            index = end + 2
            continue
        elif char in "\"'":
            quote = char
        elif char in "([{":
            depth += 1
        elif char in ")]}" or (char == "," and depth == 0):
            if char != "," and depth:
                depth -= 1
            else:
                piece = "".join(current)
                found.append((begin + len(piece) - len(piece.lstrip()), piece.strip()))
                if char != ",":
                    return found
                current = []
                begin = index + 1
                index += 1
                continue
        current.append(char)
        index += 1
    return None


def offset_findings(text, values):
    """(position, message) for numeric offsets, calls across lines included."""
    for match in ACCESSORS.finditer(text):
        args = arguments(text, match.end())
        if not args or len(args) < 2 or not re.fullmatch(NUMBER, args[1][1]):
            continue
        position, literal = args[1]
        offset = number(literal)
        if offset in values or (match[1] == "RV_FIELD" and not offset):
            continue
        yield position, f"{match[1]} offset {literal} needs a generated name"
    for match in BYTE_POINTER.finditer(text):
        if number(match[1]) not in values:
            yield match.start(1), f"byte offset {match[1]} needs a generated name"
    for match in VTABLE_SLOT.finditer(text):
        if number(match[1]) not in values:
            yield match.start(1), f"vtable slot {match[1]} / 4 needs a generated name"


def check_file(path, by_value, ranges, values):
    try:
        text = path.read_text()
    except (UnicodeDecodeError, OSError):
        return
    lines = text.splitlines()
    exempt = {
        line_number
        for line_number, line in enumerate(lines, 1)
        if MARKER.search(line) or (path.suffix == ".toml" and EXPECTED.search(line))
    }
    findings = []
    for line_number, line in enumerate(lines, 1):
        if line_number in exempt:
            continue
        literals = list(LITERAL.finditer(line))
        table_row = sum(match[1] is not None for match in literals) >= TABLE_ROW
        for match in literals:
            hexadecimal = match[1] is not None
            digits = match[1] if hexadecimal else match[2]
            value = int(digits.replace("_", ""), 16 if hexadecimal else 10)
            if value in values:
                continue
            names = by_value.get(value)
            if names:
                shown = ", ".join(sorted(names)[:3])
                findings.append((line_number, f"{match[0]} is {shown}"))
            elif hexadecimal and not table_row:
                for label, start, end in ranges:
                    if start <= value < end:
                        findings.append(
                            (
                                line_number,
                                f"{match[0]} lies in {label} and has no name; "
                                "add it to RepriseOS/reversing",
                            )
                        )
                        break
    if path.suffix in C_SUFFIXES:
        for position, message in offset_findings(text, values):
            line_number = text.count("\n", 0, position) + 1
            if line_number not in exempt:
                findings.append((line_number, message))
    for line_number, message in sorted(findings, key=lambda finding: finding[0]):
        yield f"{path}:{line_number}: {message}"


def check(paths, header, allow=None):
    by_value, ranges = read_header(header)
    base, globs, values = read_allow(allow)
    for path in sources(paths, base, globs):
        yield from check_file(path, by_value, ranges, values)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--header", required=True, help="the generated osos header")
    parser.add_argument("--allow", help="file of path globs and values to skip")
    parser.add_argument("--warn", action="store_true", help="list only, exit 0")
    parser.add_argument("paths", nargs="+")
    args = parser.parse_args(argv)
    findings = list(check(args.paths, args.header, args.allow))
    for finding in findings:
        print(finding)
    if findings and not args.warn:
        print(
            f"{len(findings)} firmware values written as numbers; use the header names "
            "or add the missing ones to RepriseOS/reversing",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
