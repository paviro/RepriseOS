# SPDX-License-Identifier: GPL-3.0-only
"""Keep the firmware header, linker script and checker in step with RepriseOS/reversing.

The lock file names the reversing repository, the pinned commit and the files to
copy, with paths in the SDK relative to the lock file:

    {
      "repository": "https://github.com/RepriseOS/reversing.git",
      "commit": "<40 hex digits>",
      "files": {"symbols/osos-2.0.5.h": "osos-2.0.5.h", "tools/names.py": "names.py"}
    }

The same script runs in RepriseOS/repriseos and RepriseOS/eapp-sdk.
"""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

SHA = re.compile(r"[0-9a-f]{40}")
DEFINE = re.compile(r"#define\s+(\w+)\b(.*)")
LINKER = re.compile(r"(\w+)\s*=\s*([^;]+);")


def git(*args, source, text=False):
    result = subprocess.run(
        ["git", "-C", str(source), *args], check=True, capture_output=True, text=text
    )
    return result.stdout


def load(lock):
    data = json.loads(lock.read_text())
    if data.get("repository") != "https://github.com/RepriseOS/reversing.git":
        raise SystemExit(f"{lock}: expected RepriseOS/reversing")
    if not SHA.fullmatch(data.get("commit", "")):
        raise SystemExit(f"{lock}: commit must be 40 hex digits")
    files = data.get("files")
    expected = (
        {
            HEADER_FILE: "osos-2.0.5.h",
            LINKER_FILE: "osos-2.0.5.ld",
            CHECKER_FILE: "names.py",
        }
        if lock.parent.name == "rvx-sdk"
        else {HEADER_FILE: "firmware/osos-2.0.5.h", CHECKER_FILE: "firmware/names.py"}
    )
    if files != expected:
        raise SystemExit(f"{lock}: files must map reversing paths to SDK paths")
    return data


def fetch(data, revision, temporary):
    """Fetch `revision` alone into the empty directory `temporary`."""
    subprocess.run(["git", "init", "--quiet", temporary], check=True)
    git("fetch", "--quiet", "--depth=1", data["repository"], revision, source=temporary)
    return Path(temporary)


def resolve(revision, source):
    commit = git(
        "rev-parse", "--verify", f"{revision}^{{commit}}", source=source, text=True
    )
    return commit.strip()


def upstream(data, commit, source):
    return {
        path: git("show", f"{commit}:{path}", source=source) for path in data["files"]
    }


def names(path, content):
    text = content.decode().replace("\\\n", " ")
    pattern = LINKER if path.endswith(".ld") else DEFINE
    found = {}
    for line in text.splitlines():
        match = pattern.match(line.strip())
        if match:
            found[match[1]] = match[2].strip()
    return found


def summary(path, old, new):
    if not path.endswith((".h", ".ld")):
        return [f"{path}: {'unchanged' if old == new else 'changed'}"]
    before, after = names(path, old), names(path, new)
    added = sorted(after.keys() - before.keys())
    removed = sorted(before.keys() - after.keys())
    changed = sorted(n for n in after.keys() & before.keys() if after[n] != before[n])
    values = {}
    for name in removed:
        values.setdefault(before[name], []).append(name)
    old_count, new_count = Counter(before.values()), Counter(after.values())
    renamed = [
        (values[after[n]].pop(), n)
        for n in added
        if after[n]
        and len(values.get(after[n], [])) == 1
        and new_count[after[n]] == 1
        and old_count[after[n]] == 1
    ]
    lines = [
        f"{path}: {len(added)} added, {len(removed)} removed, {len(changed)} changed"
    ]
    lines += [f"  same value, new name: {old} -> {new}" for old, new in renamed]
    renamed_old = {old for old, _ in renamed}
    renamed_new = {new for _, new in renamed}
    lines += [f"  + {n}" for n in added if n not in renamed_new]
    lines += [f"  - {n}" for n in removed if n not in renamed_old]
    lines += [f"  ~ {n}: {before[n]} -> {after[n]}" for n in changed]
    return lines


def check(lock, source):
    data = load(lock)
    with tempfile.TemporaryDirectory(prefix="reversing-") as temporary:
        if source is None:
            source = fetch(data, data["commit"], temporary)
        files = upstream(data, data["commit"], source)
    stale = [
        target
        for path, target in data["files"].items()
        if (lock.parent / target).read_bytes() != files[path]
    ]
    if stale:
        for target in stale:
            print(f"{lock.parent / target} differs from reversing {data['commit']}")
        print(f"Run: python3 {sys.argv[0]} {lock} update --revision {data['commit']}")
        return 1
    print(f"{lock} matches reversing {data['commit']}")
    return 0


def update(lock, revision, source):
    data = load(lock)
    with tempfile.TemporaryDirectory(prefix="reversing-") as temporary:
        if source is None:
            source = fetch(data, revision, temporary)
            revision = "FETCH_HEAD"
        commit = resolve(revision, source)
        files = upstream(data, commit, source)
    report = [f"RepriseOS/reversing@{commit}"]
    for path, target in data["files"].items():
        target = lock.parent / target
        report += summary(
            path, target.read_bytes() if target.exists() else b"", files[path]
        )
        target.write_bytes(files[path])
    data["commit"] = commit
    lock.write_text(json.dumps(data, indent=2) + "\n")
    print("\n".join(report))
    return 0


def following(lock, other, source):
    """Print the reversing revision this SDK moves to next, or nothing.

    Both SDKs move through the same revisions: the oldest commit after the pin
    that changes any generated file. When the other SDK is already ahead, this
    one moves to the other SDK's pin first.
    """
    data = load(lock)
    current = data["commit"]
    source = Path(source)

    def ancestor(a, b):
        command = ["git", "-C", str(source), "merge-base", "--is-ancestor", a, b]
        return subprocess.run(command).returncode == 0

    if not ancestor(current, "HEAD"):
        raise SystemExit("SDK pin is outside reversing main")
    if other and other != current:
        if not SHA.fullmatch(other) or not ancestor(other, "HEAD"):
            raise SystemExit("Invalid peer SDK revision")
        if ancestor(current, other):
            print(other)
        elif not ancestor(other, current):
            raise SystemExit("SDK revisions diverged")
        return 0
    paths = sorted(data["files"].keys() | set(PAIRED))
    log = git(
        "log",
        "--reverse",
        "--first-parent",
        "--format=%H",
        f"{current}..HEAD",
        "--",
        *paths,
        source=source,
        text=True,
    )
    pending = log.split()
    if pending:
        print(pending[0])
    return 0


HEADER_FILE = "symbols/osos-2.0.5.h"
LINKER_FILE = "symbols/osos-2.0.5.ld"
CHECKER_FILE = "tools/names.py"
# Files of both SDKs, so both select the same revisions.
PAIRED = (HEADER_FILE, LINKER_FILE, CHECKER_FILE)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("lock", type=Path)
    parser.add_argument("--source", help="local reversing checkout")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("check", help="compare the SDK files with the pinned revision")
    command = commands.add_parser("update", help="copy the files of another revision")
    command.add_argument("--revision", default="main")
    command = commands.add_parser("next", help="print the revision to update to")
    command.add_argument("--other", default="", help="the other SDK's pinned commit")
    args = parser.parse_args()
    if args.command == "check":
        return check(args.lock, args.source)
    if args.command == "update":
        return update(args.lock, args.revision, args.source)
    if args.source is None:
        parser.error("next needs --source")
    return following(args.lock, args.other, args.source)


if __name__ == "__main__":
    sys.exit(main())
