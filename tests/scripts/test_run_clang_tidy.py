"""Unit and integration tests for scripts/run-clang-tidy.py and .clang-tidy (D06 T02 s12)."""
from __future__ import annotations

import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "run-clang-tidy.py"
CONFIG = ROOT / ".clang-tidy"
BUILD_YML = ROOT / ".github" / "workflows" / "build.yml"


def _load_runner():
    spec = importlib.util.spec_from_file_location("recto_run_clang_tidy", SCRIPT)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


RUNNER = _load_runner()


def _no_window() -> int:
    return subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0


def _write_fake_tool(directory: Path, body: str) -> Path:
    """Create a windowless fake clang-tidy launcher (.cmd on Windows, sh on POSIX) backed by Python."""
    py_script = directory / "fake_clang_tidy.py"
    py_script.write_text(body, encoding="utf-8")
    if os.name == "nt":
        launcher = directory / "fake-clang-tidy.cmd"
        launcher.write_text(f'@"{sys.executable}" "{py_script}" %*\r\n', encoding="utf-8")
    else:
        launcher = directory / "fake-clang-tidy"
        launcher.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{py_script}" "$@"\n', encoding="utf-8")
        launcher.chmod(0o755)
    return launcher


def _make_db(directory: Path, files: list[Path]) -> Path:
    entries = [
        {
            "directory": str(directory),
            "file": str(f),
            "command": f'cl.exe /nologo /TP /W4 /WX -std:c++23 /external:IC:/inc /FS /MP4 -c "{f}"',
        }
        for f in files
    ]
    db_path = directory / "compile_commands.json"
    db_path.write_text(json.dumps(entries, indent=2), encoding="utf-8")
    return db_path


def _run_cli(args: list[str], env_extra: dict[str, str] | None = None, timeout: float = 60.0) -> subprocess.CompletedProcess:
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        cwd=str(ROOT),
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
        creationflags=_no_window(),
    )


class RunClangTidyUnitTests(unittest.TestCase):
    def test_sanitize_arguments_strips_msvc_only_and_adds_clang_flags(self):
        raw = [
            r"C:\VS\cl.exe",
            "/nologo", "/TP", "/MP8", "/FS", "/Zf", "/Fdfoo.pdb",
            "/Yupch.h", "/Ycpch.h", "/Fppch.pch", "/sourceDependenciesfoo.json",
            "/RTC1", "/JMC", "/sdl", "/analyze", "/errorReport:queue",
            "/Gm", "/Qpar", "/diagnostics:column", "/external:W4",
            r"/external:IC:\Program Files\MSVC\include",
            "-std:c++23", "/WX", "-c", "src/pdf/error.cpp",
        ]
        cleaned = RUNNER.sanitize_arguments(raw)
        self.assertEqual(cleaned[0], "clang-cl")
        self.assertIn("/std:c++23preview", cleaned)
        self.assertIn("-fms-compatibility-version=19.52", cleaned)
        self.assertIn("-Wno-unknown-argument", cleaned)
        for dropped in ("/MP8", "/FS", "/Zf", "/Fdfoo.pdb", "/Yupch.h", "/RTC1", "/WX", "-std:c++23", "/external:W4"):
            self.assertNotIn(dropped, cleaned)
        self.assertTrue(any(tok == "src/pdf/error.cpp" for tok in cleaned))

    def test_compute_workers_respects_memory_cores_and_env(self):
        self.assertEqual(RUNNER.compute_workers(0, jobs_env="", avail_mb=2000, cores=12), 1)
        self.assertEqual(RUNNER.compute_workers(0, jobs_env="", avail_mb=2048 + 1536 * 3, cores=12), 3)
        self.assertEqual(RUNNER.compute_workers(0, jobs_env="", avail_mb=64000, cores=8), 8)
        self.assertEqual(RUNNER.compute_workers(0, jobs_env="2", avail_mb=64000, cores=8), 2)
        self.assertEqual(RUNNER.compute_workers(4, jobs_env="2", avail_mb=64000, cores=8), 2)
        with self.assertRaises(ValueError):
            RUNNER.compute_workers(0, jobs_env="0", avail_mb=64000, cores=8)
        with self.assertRaises(ValueError):
            RUNNER.compute_workers(0, jobs_env="99", avail_mb=64000, cores=8)

    def test_clean_run_exits_0_and_checks_every_entry(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            seen_log = tdir / "seen.txt"
            files = [tdir / "a.cpp", tdir / "b.cpp", tdir / "c.cpp"]
            for f in files:
                f.write_text("int f() { return 0; }\n", encoding="utf-8")
            db = _make_db(tdir, files)
            tool = _write_fake_tool(
                tdir,
                f"import sys\nwith open({str(seen_log)!r}, 'a', encoding='utf-8') as fh:\n    fh.write(sys.argv[-1] + '\\n')\n",
            )
            res = _run_cli(
                ["--db", str(db), "--config", str(CONFIG), "--skip-inventory-check", "--jobs", "2"],
                {"RECTO_CLANG_TIDY": str(tool)},
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("0 findings across 3/3", res.stdout)
            checked = {Path(ln.strip()).name for ln in seen_log.read_text(encoding="utf-8").splitlines() if ln.strip()}
            self.assertEqual(checked, {"a.cpp", "b.cpp", "c.cpp"})

    def test_finding_exits_1_and_deduplicates_shared_header_keeping_distinct(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            files = [tdir / "a.cpp", tdir / "b.cpp"]
            for f in files:
                f.write_text("", encoding="utf-8")
            db = _make_db(tdir, files)
            shared_hdr = str(tdir / "src" / "shared.h")
            tool = _write_fake_tool(
                tdir,
                f"""import sys
target = sys.argv[-1]
print(f"{shared_hdr}:12:5: error: 'x' used after it was moved [bugprone-use-after-move,-warnings-as-errors]")
if target.endswith("b.cpp"):
    print(f"{{target}}:20:3: error: unnecessary copy [performance-unnecessary-value-param,-warnings-as-errors]")
sys.exit(1)
""",
            )
            res = _run_cli(
                ["--db", str(db), "--config", str(CONFIG), "--skip-inventory-check"],
                {"RECTO_CLANG_TIDY": str(tool)},
            )
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
            lines = [ln for ln in res.stdout.splitlines() if ln.strip()]
            self.assertEqual(len(lines), 2, lines)
            self.assertEqual(sum("shared.h:12:5:" in ln for ln in lines), 1)
            self.assertEqual(sum("performance-unnecessary-value-param" in ln for ln in lines), 1)

    def test_missing_malformed_and_missing_tool_exit_2(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            dummy_tool = _write_fake_tool(tdir, "import sys; sys.exit(0)\n")
            # Missing DB
            res = _run_cli(
                ["--db", str(tdir / "nope.json"), "--config", str(CONFIG), "--skip-inventory-check"],
                {"RECTO_CLANG_TIDY": str(dummy_tool)},
            )
            self.assertEqual(res.returncode, 2)
            self.assertIn("compile database not found", res.stderr)

            # Malformed JSON DB
            bad_db = tdir / "bad.json"
            bad_db.write_text("{not valid json", encoding="utf-8")
            res2 = _run_cli(
                ["--db", str(bad_db), "--config", str(CONFIG), "--skip-inventory-check"],
                {"RECTO_CLANG_TIDY": str(dummy_tool)},
            )
            self.assertEqual(res2.returncode, 2)
            self.assertIn("malformed JSON", res2.stderr)

            # Missing tool
            f = tdir / "a.cpp"
            f.write_text("", encoding="utf-8")
            good_db = _make_db(tdir, [f])
            res3 = _run_cli(
                ["--db", str(good_db), "--config", str(CONFIG), "--skip-inventory-check"],
                {"RECTO_CLANG_TIDY": str(tdir / "missing-clang-tidy.exe")},
            )
            self.assertEqual(res3.returncode, 2)
            self.assertIn("clang-tidy.exe not found", res3.stderr)

    def test_stale_database_missing_one_real_source_refused_with_exit_2(self):
        real_db = ROOT / "build" / "compile_commands.json"
        if not real_db.is_file():
            self.skipTest("build/compile_commands.json not built")
        entries = json.loads(real_db.read_text(encoding="utf-8"))
        self.assertGreater(len(entries), 1)
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            trimmed = tdir / "compile_commands.json"
            trimmed.write_text(json.dumps(entries[:-1], indent=2), encoding="utf-8")
            dummy_tool = _write_fake_tool(tdir, "import sys; sys.exit(0)\n")
            res = _run_cli(
                ["--db", str(trimmed), "--config", str(CONFIG), "--root", str(ROOT)],
                {"RECTO_CLANG_TIDY": str(dummy_tool)},
            )
            self.assertEqual(res.returncode, 2, res.stdout + res.stderr)
            self.assertIn("completeness check", res.stderr)
            self.assertIn(r".\build.cmd -Platform x64 -Configuration Debug -SkipTests", res.stderr)

    def test_crash_and_compiler_error_exit_2_naming_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            files = [tdir / "ok.cpp", tdir / "crash.cpp", tdir / "bad_syntax.cpp"]
            for f in files:
                f.write_text("", encoding="utf-8")
            db = _make_db(tdir, files)
            tool = _write_fake_tool(
                tdir,
                """import sys
target = sys.argv[-1]
if target.endswith("crash.cpp"):
    sys.stderr.write("Assertion failed: internal clang-tidy crash\\n")
    sys.exit(139)
if target.endswith("bad_syntax.cpp"):
    print(f"{target}:3:1: error: unknown type name 'Bogus' [clang-diagnostic-error]")
    sys.exit(1)
sys.exit(0)
""",
            )
            res = _run_cli(
                ["--db", str(db), "--config", str(CONFIG), "--skip-inventory-check"],
                {"RECTO_CLANG_TIDY": str(tool)},
            )
            self.assertEqual(res.returncode, 2, res.stdout + res.stderr)
            self.assertIn("crash.cpp", res.stderr)
            self.assertIn("bad_syntax.cpp", res.stderr)
            self.assertIn("compiler error prevented analysis", res.stderr)

    def test_mixed_finding_and_crash_in_both_orders_exits_2_preserving_findings(self):
        for crash_first in (True, False):
            with self.subTest(crash_first=crash_first), tempfile.TemporaryDirectory() as tmp:
                tdir = Path(tmp)
                files = [tdir / "finding.cpp", tdir / "crash.cpp"]
                for f in files:
                    f.write_text("", encoding="utf-8")
                db = _make_db(tdir, files)
                delay_finding = 0.25 if crash_first else 0.0
                delay_crash = 0.0 if crash_first else 0.25
                tool = _write_fake_tool(
                    tdir,
                    f"""import sys, time
target = sys.argv[-1]
if target.endswith("finding.cpp"):
    time.sleep({delay_finding})
    print(f"{{target}}:4:2: error: use after move [bugprone-use-after-move,-warnings-as-errors]")
    sys.exit(1)
time.sleep({delay_crash})
sys.stderr.write("segfault\\n")
sys.exit(139)
""",
                )
                res = _run_cli(
                    ["--db", str(db), "--config", str(CONFIG), "--skip-inventory-check", "--jobs", "2"],
                    {"RECTO_CLANG_TIDY": str(tool)},
                )
                self.assertEqual(res.returncode, 2, res.stdout + res.stderr)
                self.assertIn("bugprone-use-after-move", res.stdout)
                self.assertIn("crash.cpp", res.stderr)

    def test_peak_concurrency_bounded_by_recto_build_jobs(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            files = [tdir / f"u{i}.cpp" for i in range(6)]
            for f in files:
                f.write_text("", encoding="utf-8")
            db = _make_db(tdir, files)
            active_dir = tdir / "active"
            active_dir.mkdir()
            peak_file = tdir / "peak.txt"
            tool = _write_fake_tool(
                tdir,
                f"""import os, pathlib, sys, time
ad = pathlib.Path({str(active_dir)!r})
pf = pathlib.Path({str(peak_file)!r})
marker = ad / f"{{os.getpid()}}.lock"
marker.write_text("1", encoding="utf-8")
try:
    count = len(list(ad.glob("*.lock")))
    with open(pf, "a", encoding="utf-8") as fh:
        fh.write(f"{{count}}\\n")
    time.sleep(0.25)
finally:
    marker.unlink(missing_ok=True)
""",
            )
            res = _run_cli(
                ["--db", str(db), "--config", str(CONFIG), "--skip-inventory-check"],
                {"RECTO_CLANG_TIDY": str(tool), "RECTO_BUILD_JOBS": "2"},
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            counts = [int(x) for x in peak_file.read_text(encoding="utf-8").splitlines() if x.strip()]
            self.assertTrue(counts)
            self.assertLessEqual(max(counts), 2, f"observed concurrency {counts} exceeded RECTO_BUILD_JOBS=2")

    def test_timeout_kills_descendant_process_tree(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            f = tdir / "hang.cpp"
            f.write_text("", encoding="utf-8")
            db = _make_db(tdir, [f])
            pid_file = tdir / "grandchild.pid"
            tool = _write_fake_tool(
                tdir,
                f"""import pathlib, subprocess, sys, time
flags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"], creationflags=flags)
pathlib.Path({str(pid_file)!r}).write_text(str(child.pid), encoding="utf-8")
time.sleep(60)
""",
            )
            res = _run_cli(
                ["--db", str(db), "--config", str(CONFIG), "--skip-inventory-check", "--timeout", "1.5"],
                {"RECTO_CLANG_TIDY": str(tool)},
                timeout=30.0,
            )
            self.assertEqual(res.returncode, 2, res.stdout + res.stderr)
            self.assertIn("timed out", res.stderr)
            self.assertTrue(pid_file.is_file())
            gpid = int(pid_file.read_text(encoding="utf-8").strip())
            time.sleep(0.3)
            if os.name == "nt":
                probe = subprocess.run(
                    ["tasklist", "/FI", f"PID eq {gpid}", "/NH"],
                    capture_output=True, text=True, creationflags=_no_window(),
                )
                self.assertNotIn(str(gpid), probe.stdout, f"grandchild PID {gpid} survived timeout")


class ClangTidyConfigAndWorkflowTests(unittest.TestCase):
    def test_config_verifies_and_enables_all_five_families(self):
        ct = RUNNER.find_clang_tidy()
        if ct is None:
            self.skipTest("VS clang-tidy.exe not installed")
        ver = subprocess.run(
            [str(ct), "--verify-config"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=30, creationflags=_no_window(),
        )
        self.assertEqual(ver.returncode, 0, ver.stdout + ver.stderr)

        lst = subprocess.run(
            [str(ct), "--list-checks"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=30, creationflags=_no_window(),
        )
        self.assertEqual(lst.returncode, 0, lst.stdout + lst.stderr)
        checks = {ln.strip() for ln in lst.stdout.splitlines() if ln.startswith("    ")}
        for family in ("bugprone-", "cert-", "concurrency-", "clang-analyzer-", "performance-"):
            self.assertTrue(any(c.startswith(family) for c in checks), f"no checks enabled for {family}")
        self.assertIn("bugprone-use-after-move", checks)

        cfg_text = CONFIG.read_text(encoding="utf-8")
        m = re.search(r"HeaderFilterRegex:\s*'([^']+)'", cfg_text)
        self.assertIsNotNone(m)
        assert m is not None
        hre = re.compile(m.group(1))
        for must_match in (
            r"D:\GitHub\Recto\src\pdf\error.h",
            "src/pdf/error.h",
            r"D:\GitHub\Recto\libs\vellum\window.h",
            "libs/vellum/window.h",
        ):
            self.assertIsNotNone(hre.search(must_match), f"HeaderFilterRegex missed {must_match}")
        for must_skip in (
            r"D:\GitHub\Recto\vcpkg_installed\x64-windows\include\gtest\gtest.h",
            r"C:\Program Files (x86)\Windows Kits\10\include\10.0.26100.0\um\windows.h",
        ):
            self.assertIsNone(hre.search(must_skip), f"HeaderFilterRegex unexpectedly matched {must_skip}")

    def test_build_yml_clang_tidy_job_checks_out_requested_sha_without_suppression(self):
        text = BUILD_YML.read_text(encoding="utf-8")
        self.assertIn("\n  clang-tidy:\n", text)
        job_block = text.split("\n  clang-tidy:\n", 1)[1].split("\n  ", 1)[0]
        self.assertIn("inputs.sha || github.sha", job_block)
        self.assertIn("scripts/run-clang-tidy.py", job_block)
        self.assertNotIn("continue-on-error: true", job_block)
        self.assertNotIn("|| true", job_block)


if __name__ == "__main__":
    unittest.main()
