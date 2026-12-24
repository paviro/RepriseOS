# SPDX-License-Identifier: GPL-3.0-only
"""Firmware symbol sync: check, update, next and the name summary."""

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import firmware_symbols

HEADER = "symbols/osos-2.0.5.h"
LINKER = "symbols/osos-2.0.5.ld"
CHECKER = "tools/names.py"


class FirmwareSymbolsTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.source = self.root / "reversing"
        (self.source / "symbols").mkdir(parents=True)
        (self.source / "tools").mkdir()
        self.git("init", "--quiet", "-b", "main")
        self.git("config", "user.email", "test@example.com")
        self.git("config", "user.name", "Test")
        self.git("config", "commit.gpgsign", "false")
        self.commits = [
            self.commit("#define ADDR_A 0x08000000\n", "A = 0x08000000;\n"),
            self.commit("#define ADDR_B 0x08000000\n", "B = 0x08000000;\n"),
            self.commit("#define ADDR_B 0x08000000\n", "B = 0x08000000;\n", "x"),
            self.commit("#define ADDR_B 0x08000004\n", "B = 0x08000004;\n"),
        ]
        self.sdk = self.root / "rvx-sdk"
        self.sdk.mkdir()
        self.lock = self.sdk / "reversing.lock"
        self.lock.write_text(
            json.dumps(
                {
                    "repository": "https://github.com/RepriseOS/reversing.git",
                    "commit": self.commits[0],
                    "files": {
                        HEADER: "osos-2.0.5.h",
                        LINKER: "osos-2.0.5.ld",
                        CHECKER: "names.py",
                    },
                }
            )
        )
        (self.sdk / "osos-2.0.5.h").write_text("#define ADDR_A 0x08000000\n")
        (self.sdk / "osos-2.0.5.ld").write_text("A = 0x08000000;\n")
        (self.sdk / "names.py").write_text("# checker 1\n")

    def git(self, *args):
        return subprocess.check_output(
            ["git", "-C", str(self.source), *args], text=True
        ).strip()

    def commit(self, header, linker, other=None, checker="# checker 1\n"):
        (self.source / HEADER).write_text(header)
        (self.source / LINKER).write_text(linker)
        (self.source / CHECKER).write_text(checker)
        if other:
            (self.source / "README").write_text(other)
        self.git("add", "-A")
        self.git("commit", "--quiet", "--allow-empty", "-m", "change")
        return self.git("rev-parse", "HEAD")

    def run_tool(self, *args):
        output = io.StringIO()
        argv = ["firmware_symbols.py", str(self.lock), "--source", str(self.source)]
        with contextlib.redirect_stdout(output):
            sys.argv = argv + list(args)
            code = firmware_symbols.main()
        return code, output.getvalue()

    def test_check_accepts_the_pinned_files(self):
        self.assertEqual(self.run_tool("check")[0], 0)

    def test_check_rejects_an_edited_file(self):
        (self.sdk / "osos-2.0.5.h").write_text("#define ADDR_A 0x08000002\n")
        code, output = self.run_tool("check")
        self.assertEqual(code, 1)
        self.assertIn("osos-2.0.5.h differs", output)

    def test_update_copies_files_and_reports_names(self):
        code, output = self.run_tool("update", "--revision", self.commits[3])
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(self.lock.read_text())["commit"], self.commits[3])
        self.assertEqual((self.sdk / "osos-2.0.5.ld").read_text(), "B = 0x08000004;\n")
        self.assertIn("1 added, 1 removed, 0 changed", output)
        self.assertEqual(self.run_tool("check")[0], 0)

    def test_summary_pairs_renames_by_value(self):
        lines = firmware_symbols.summary(
            HEADER, b"#define ADDR_A 0x1\n", b"#define ADDR_B 0x1\n"
        )
        self.assertIn("  same value, new name: ADDR_A -> ADDR_B", lines)

    def test_next_takes_the_oldest_generated_change(self):
        self.assertEqual(self.run_tool("next")[1].strip(), self.commits[1])
        self.run_tool("update", "--revision", self.commits[1])
        # The README-only commit is skipped.
        self.assertEqual(self.run_tool("next")[1].strip(), self.commits[3])

    def test_next_catches_up_with_the_other_sdk(self):
        output = self.run_tool("next", "--other", self.commits[3])[1]
        self.assertEqual(output.strip(), self.commits[3])

    def test_next_waits_when_the_other_sdk_is_behind(self):
        self.run_tool("update", "--revision", self.commits[1])
        self.assertEqual(self.run_tool("next", "--other", self.commits[0])[1], "")

    def test_check_rejects_an_incomplete_lock(self):
        data = json.loads(self.lock.read_text())
        del data["files"][LINKER]
        self.lock.write_text(json.dumps(data))
        with self.assertRaises(SystemExit):
            self.run_tool("check")

    def test_linker_only_change_updates_eapp_pin(self):
        self.lock = self.root / "reversing.lock"
        (self.root / "firmware").mkdir()
        (self.root / "firmware/osos-2.0.5.h").write_text("#define ADDR_B 0x08000004\n")
        (self.root / "firmware/names.py").write_text("# checker 1\n")
        self.lock.write_text(
            json.dumps(
                {
                    "repository": "https://github.com/RepriseOS/reversing.git",
                    "files": {
                        HEADER: "firmware/osos-2.0.5.h",
                        CHECKER: "firmware/names.py",
                    },
                    "commit": self.commits[3],
                }
            )
        )
        commit = self.commit("#define ADDR_B 0x08000004\n", "C = 0x08000008;\n")
        self.assertEqual(self.run_tool("next")[1].strip(), commit)
        self.run_tool("update", "--revision", commit)
        self.assertEqual(self.run_tool("check")[0], 0)

    def test_checker_change_moves_both_sdks(self):
        self.run_tool("update", "--revision", self.commits[3])
        (self.sdk / "names.py").unlink()
        commit = self.commit(
            "#define ADDR_B 0x08000004\n", "B = 0x08000004;\n", checker="# checker 2\n"
        )
        self.assertEqual(self.run_tool("next")[1].strip(), commit)
        output = self.run_tool("update", "--revision", commit)[1]
        self.assertIn("tools/names.py: changed", output)
        self.assertEqual((self.sdk / "names.py").read_text(), "# checker 2\n")

    def test_next_ignores_an_other_sdk_behind(self):
        self.run_tool("update", "--revision", self.commits[3])
        self.assertEqual(self.run_tool("next", "--other", self.commits[1])[1], "")


if __name__ == "__main__":
    unittest.main()
