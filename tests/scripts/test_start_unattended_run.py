"""scripts/start-unattended-run.ps1, driven with a fake `op`, a fake `claude` and a fake `agy` first on PATH: the
Claude Code session gets the 1Password token in its environment and nowhere else, cannot ask questions, and is told
the clone it runs in; the Antigravity session runs Orchestrator (Carbon) and never gets that token; and both Desktop
shortcuts are written with their runner's badged icon in pure stdlib Python."""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
LAUNCHER = ROOT / "scripts" / "start-unattended-run.ps1"
ICON_SCRIPT = ROOT / "scripts" / "campaign-icon.py"
POWERSHELL = shutil.which("pwsh")
TOKEN = "fake-token-0123456789"

_icon_spec = importlib.util.spec_from_file_location("recto_campaign_icon", ICON_SCRIPT)
assert _icon_spec is not None and _icon_spec.loader is not None
_icon_mod = importlib.util.module_from_spec(_icon_spec)
_icon_spec.loader.exec_module(_icon_mod)

FAKE_CLAUDE = """
$record = @{
    program = [System.IO.Path]::GetFileNameWithoutExtension($PSCommandPath)
    args = @($args | Select-Object -SkipLast 1)
    goal = [string]$args[-1]
    token_matches = ($env:CLAUDE_CODE_OAUTH_TOKEN -ceq $env:RECTO_TEST_EXPECTED_TOKEN)
    token_set = [bool]$env:CLAUDE_CODE_OAUTH_TOKEN
    unattended_env = [string]$env:CONCLAVE_UNATTENDED_RUN
}
$record | ConvertTo-Json | Set-Content -Encoding utf8 $env:RECTO_TEST_RECORD
exit 0
"""


def no_window() -> int:
    """The creation flags for every process this file starts: no console window on Windows, where a parent without a
    console of its own would otherwise open a visible one for each child; nothing elsewhere."""
    return subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0


@unittest.skipUnless(POWERSHELL, "needs PowerShell 7")
class Launcher(unittest.TestCase):
    def run_launcher(self, *switches: str, op_exit: int = 0, op_hangs: bool = False, with_op: bool = True,
                     before: str = "", after: str = "", inherited_token: str = "",
                     extra: dict[str, str] | None = None) -> tuple[subprocess.CompletedProcess, dict | None]:
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            for name, text in (extra or {}).items():  # more fakes beside the others
                (tmp / name).write_text(text, encoding="utf-8")
            for runner in ("claude", "agy", "codex"):  # each fake records its own name
                (tmp / f"{runner}.ps1").write_text(FAKE_CLAUDE, encoding="utf-8")
            if with_op:
                # op is started as a process, so the fake is a batch file; a hanging one stands for an unanswered prompt.
                wait = "ping -n 60 127.0.0.1 >nul\n" if op_hangs else ""
                say = f"echo {TOKEN}\n" if op_exit == 0 else ""
                (tmp / "op.cmd").write_text(f"@echo off\n{wait}{say}exit /b {op_exit}\n", encoding="utf-8", newline="\r\n")
            record = tmp / "record.json"
            path_entries = [str(tmp)]
            for entry in os.environ["PATH"].split(os.pathsep):
                if not with_op and entry and (Path(entry) / "op.exe").exists():
                    continue
                path_entries.append(entry)
            env = dict(os.environ, PATH=os.pathsep.join(path_entries), RECTO_TEST_RECORD=str(record),
                       RECTO_TEST_EXPECTED_TOKEN=TOKEN)
            if extra and "scheduler.json" in extra:
                env["CONCLAVE_SCHEDULER_RECORDS"] = str(tmp / "scheduler.json")
            env.pop("CLAUDE_CODE_OAUTH_TOKEN", None)
            env.pop("CONCLAVE_UNATTENDED_RUN", None)
            if inherited_token:
                env["CLAUDE_CODE_OAUTH_TOKEN"] = inherited_token
            command = f"{before}; & '{LAUNCHER}' {' '.join(switches)}; {after}"
            run = subprocess.run([POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", command],
                                 capture_output=True, text=True, encoding="utf-8", errors="replace",
                                 timeout=180, env=env, creationflags=no_window())
            seen = json.loads(record.read_text(encoding="utf-8-sig")) if record.exists() else None
            return run, seen

    def test_codex_cannot_start_a_writer_campaign(self):
        run, seen = self.run_launcher("-Runner", "codex", inherited_token=TOKEN)
        self.assertNotEqual(run.returncode, 0)
        self.assertIsNone(seen)
        self.assertNotIn(TOKEN, run.stdout + run.stderr)

    def test_the_session_gets_the_token_in_its_environment_and_never_on_screen_or_in_arguments(self):
        run, seen = self.run_launcher()
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertTrue(seen["token_matches"])
        self.assertEqual(seen["unattended_env"], "1")
        self.assertNotIn(TOKEN, run.stdout + run.stderr)
        self.assertNotIn(TOKEN, json.dumps(seen["args"]) + seen["goal"])
        self.assertIn("Sign-in: the one-year token from 1Password.", run.stdout)

    def test_portable_env_token_works_without_1password_installed(self):
        run, seen = self.run_launcher(with_op=False, inherited_token=TOKEN)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertTrue(seen["token_matches"])
        self.assertNotIn(TOKEN, run.stdout + run.stderr)
        self.assertIn("Sign-in: CLAUDE_CODE_OAUTH_TOKEN from environment.", run.stdout)

    def test_the_session_runs_unattended_on_the_newest_opus_and_cannot_ask(self):
        run, seen = self.run_launcher()
        self.assertEqual(seen["args"], ["--dangerously-skip-permissions", "--disallowedTools", "AskUserQuestion",
                                        "--model", "opus", "--name", "Recto Claude campaign"])
        self.assertTrue(seen["goal"].startswith("/goal "))

    def test_the_goal_names_the_clone_the_launcher_is_in(self):
        run, seen = self.run_launcher()
        self.assertIn(f"todo/implementation-plan.md in {ROOT})", seen["goal"])
        self.assertNotIn("{ROOT}", seen["goal"])
        self.assertIn(r"build\python.cmd scripts/todo-graph.py query stats", seen["goal"])
        self.assertNotIn("`python scripts/", seen["goal"])
        self.assertLessEqual(len(seen["goal"]), 4000)

    def test_a_failed_1password_read_is_said_and_the_run_starts_on_the_stored_login(self):
        run, seen = self.run_launcher(op_exit=1)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertFalse(seen["token_set"])
        self.assertIn("1Password did not give the token", run.stdout + run.stderr)

    def test_the_shell_left_open_after_the_session_does_not_keep_the_token(self):
        run, seen = self.run_launcher(after="Write-Output \"TOKEN_LEFT=$([bool]$env:CLAUDE_CODE_OAUTH_TOKEN)\"")
        self.assertTrue(seen["token_matches"])
        self.assertIn("TOKEN_LEFT=False", run.stdout)

    def test_an_unanswered_1password_prompt_is_stopped_and_the_run_starts(self):
        run, seen = self.run_launcher("-TokenTimeoutSeconds", "2", op_hangs=True)
        self.assertFalse(seen["token_set"])
        self.assertIn("did not answer within 2 seconds", run.stdout + run.stderr)
        self.assertIn("starting on the stored Claude Code login", run.stdout + run.stderr)

    def test_print_only_starts_nothing_and_prints_no_token(self):
        run, seen = self.run_launcher("-PrintOnly")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIsNone(seen)
        self.assertNotIn(TOKEN, run.stdout + run.stderr)
        self.assertIn("--disallowedTools AskUserQuestion", run.stdout)

    def test_the_carbon_runner_starts_antigravity_on_orchestrator_carbon_without_claudes_token(self):
        run, seen = self.run_launcher("-Runner", "agy", inherited_token="inherited-token-abc")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(seen["program"], "agy")
        self.assertEqual(seen["args"], ["--model", "gemini-4-neon-medium", "--effort", "medium", "--dangerously-skip-permissions", "-i"])
        self.assertTrue(seen["goal"].startswith("/goal "))
        self.assertNotIn("hydrogen", seen["goal"].lower())
        self.assertFalse(seen["token_set"])
        self.assertEqual(seen["unattended_env"], "1")
        self.assertNotIn("1Password", run.stdout + run.stderr)
        self.assertIn("own account on this PC", run.stdout)

    def test_the_claude_runner_is_the_default(self):
        run, seen = self.run_launcher()
        self.assertEqual(seen["program"], "claude")

    def test_install_shortcut_writes_one_badged_shortcut_for_each_runner_and_removes_the_old_one(self):
        folder = "(Split-Path $env:RECTO_TEST_RECORD)"
        before = (f"$desk = Join-Path {folder} 'desk'; $icons = Join-Path {folder} 'icons'; "
                  "New-Item -ItemType Directory $desk | Out-Null; "
                  "Set-Content (Join-Path $desk 'Recto - Process Plan (Unattended).lnk') 'old'; "
                  "Set-Content (Join-Path $desk 'Recto Codex campaign.lnk') 'retired'")
        after = ("$shell = New-Object -ComObject WScript.Shell; "
                 "$found = @(Get-ChildItem $desk | Sort-Object Name | ForEach-Object { "
                 "$s = $shell.CreateShortcut($_.FullName); @{ name = $_.Name; target = $s.TargetPath; "
                 "arguments = $s.Arguments; folder = $s.WorkingDirectory; icon = $s.IconLocation; "
                 "icon_exists = (Test-Path -LiteralPath ($s.IconLocation -replace ',0$', '')); "
                 "description = $s.Description; style = $s.WindowStyle } }); "
                 "'FOUND=' + (ConvertTo-Json -Compress -InputObject $found)")
        run, seen = self.run_launcher("-InstallShortcut", "-ShortcutFolder", "$desk", "-IconFolder", "$icons",
                                      before=before, after=after)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIsNone(seen)  # installing the shortcuts starts no session
        found = json.loads(next(ln for ln in run.stdout.splitlines() if ln.startswith("FOUND="))[len("FOUND="):])
        self.assertEqual([s["name"] for s in found], ["Recto Claude campaign.lnk", "Recto Gemini campaign.lnk"])
        for shortcut, runner, badge, where in zip(found, ("claude", "agy"), ("claude", "carbon"),
                                                  ("Claude Code", "Google Antigravity on Gemini 4 Neon (medium effort)")):
            self.assertEqual(Path(shortcut["target"]).stem.lower(), "pwsh")
            self.assertEqual(shortcut["arguments"],
                             f'-NoLogo -NoExit -NoProfile -ExecutionPolicy Bypass -File "{LAUNCHER}" -Runner {runner}')
            self.assertEqual(Path(shortcut["folder"]), ROOT)
            self.assertEqual(shortcut["description"], f"Start the unattended Recto campaign in {where}")
            self.assertEqual(shortcut["style"], 1)
            self.assertTrue(shortcut["icon_exists"], shortcut["icon"])
            self.assertTrue(shortcut["icon"].endswith(f"recto-campaign-{badge}.ico,0"), shortcut["icon"])

    @staticmethod
    def fake_scheduler(records):
        """Task Scheduler's records for run.py --check-installed (CONCLAVE_SCHEDULER_RECORDS, its tests-only stand-in)."""
        return {"scheduler.json": json.dumps(records)}

    def healthy_records(self):
        tasks = json.loads((ROOT / ".conclave" / "automations" / "tasks.json").read_text(encoding="utf-8"))["tasks"]
        tools = os.environ.get("RECTO_TOOLS_DIR", "").strip() or str(ROOT / ".tools")
        return [{"name": task["name"], "script": str(ROOT / ".conclave" / "automations" / "run.py"),
                 "workdir": str(ROOT), "executable": str(Path(tools) / "cpython" / "current" / "pythonw.exe"),
                 "enabled": True, "last_result": 0} for task in tasks]

    @unittest.skipUnless(os.name == "nt", "the Task Scheduler reader runs on Windows")
    def test_it_warns_when_the_scheduled_tasks_are_not_this_clone_s(self):
        run, _ = self.run_launcher("-PrintOnly", extra=self.fake_scheduler([]))
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        said = " ".join((run.stdout + run.stderr).split())
        self.assertIn("WARNING: Scheduled tasks: missing: ", said)
        self.assertIn("missing: recto-ci-watch: not registered", said)
        self.assertIn("next: pwsh .conclave/automations/install.ps1", said)
        run, _ = self.run_launcher("-PrintOnly", extra=self.fake_scheduler(self.healthy_records()))
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertNotIn("Scheduled tasks:", run.stdout + run.stderr)
        self.assertIn("task(s) registered for this clone", run.stdout)

    def test_every_process_this_file_starts_opens_no_window(self):
        self.assertEqual(no_window(), 0x08000000 if os.name == "nt" else 0)
        with mock.patch.object(subprocess, "run", wraps=subprocess.run) as run, \
                mock.patch.object(subprocess, "Popen", wraps=subprocess.Popen) as popen:
            self.run_launcher("-PrintOnly")
        # subprocess.run starts its process through Popen, so Popen sees every start, however it was asked for.
        self.assertTrue(run.call_args_list)
        # The message names the program only: the call carries the whole environment, which is never printed.
        for call in run.call_args_list + popen.call_args_list:
            self.assertEqual(call.kwargs.get("creationflags"), no_window(), Path(call.args[0][0]).name)

    @unittest.skipUnless(os.name == "nt", "Windows .tools/ CPython launcher path")
    def test_print_only_and_install_shortcut_succeed_without_system_python_on_path(self):
        py_names = ("python.exe", "python3.exe", "python.cmd", "python.bat", "py.exe")
        stripped_path = os.pathsep.join(
            entry for entry in os.environ.get("PATH", "").split(os.pathsep)
            if entry and not any((Path(entry) / n).exists() for n in py_names)
        )
        with mock.patch.dict(os.environ, {"PATH": stripped_path}):
            run_print, seen_print = self.run_launcher("-PrintOnly")
            self.assertEqual(run_print.returncode, 0, run_print.stdout + run_print.stderr)
            self.assertIsNone(seen_print)
            self.assertNotIn("self-test failed", (run_print.stdout + run_print.stderr).lower())

            folder = "(Split-Path $env:RECTO_TEST_RECORD)"
            before = f"$desk = Join-Path {folder} 'desk2'; $icons = Join-Path {folder} 'icons2'; New-Item -ItemType Directory $desk | Out-Null"
            after = "'SHORTCUT_COUNT=' + @(Get-ChildItem $desk -Filter '*.lnk').Count"
            run_sc, seen_sc = self.run_launcher("-InstallShortcut", "-ShortcutFolder", "$desk", "-IconFolder", "$icons",
                                                before=before, after=after)
            self.assertEqual(run_sc.returncode, 0, run_sc.stdout + run_sc.stderr)
            self.assertIsNone(seen_sc)
            self.assertIn("SHORTCUT_COUNT=2", run_sc.stdout)


class CampaignIcon(unittest.TestCase):
    @staticmethod
    def _pixel(rgba: bytearray, size: int, x: int, y: int) -> tuple[int, int, int, int]:
        o = (y * size + x) * 4
        return rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3]

    def test_the_icon_keeps_every_size_and_carries_the_badge_bottom_right(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "badged.ico"
            base_ico = ROOT / "resources" / "ico" / "recto.ico"
            run = subprocess.run([sys.executable, str(ICON_SCRIPT), "badge", str(base_ico), "claude", str(target)],
                                 capture_output=True, text=True, timeout=120, creationflags=no_window())
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(os.listdir(tmp), ["badged.ico"])  # no partial file is left beside it
            plain = _icon_mod.read_ico((ROOT / "resources" / "ico" / "recto.ico").read_bytes())
            badged = _icon_mod.read_ico(target.read_bytes())
            self.assertEqual(sorted(badged), list(_icon_mod.SIZES))
            self.assertTrue(set(plain).issubset(badged))
            for size in (16, 256):
                at = round(size * 0.75)  # the badge's centre (white runner mark at >= 32px, solid badge colour below)
                expected = (255, 255, 255, 255) if size >= _icon_mod.MARK_FROM else (217, 119, 87, 255)
                for got, want in zip(self._pixel(badged[size][2], size, at, at), expected):
                    self.assertAlmostEqual(got, want, delta=0 if size == 256 else 6)
                self.assertEqual(self._pixel(badged[size][2], size, 1, 1),
                                 self._pixel(plain[size][2], size, 1, 1))

    def test_a_bad_colour_is_refused_and_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            base_ico = ROOT / "resources" / "ico" / "recto.ico"
            run = subprocess.run([sys.executable, str(ICON_SCRIPT), "badge", str(base_ico), "orange", str(Path(tmp) / "badged.ico")],
                                 capture_output=True, text=True, timeout=120, creationflags=no_window())
            self.assertEqual(run.returncode, 2)
            self.assertEqual(os.listdir(tmp), [])


if __name__ == "__main__":
    unittest.main()
