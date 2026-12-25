#!/usr/bin/env python3
"""Run Visual Studio clang-tidy over every translation unit in build/compile_commands.json (D06 T02 s12).

    build\\python.cmd scripts/run-clang-tidy.py
    build\\python.cmd scripts/run-clang-tidy.py --jobs 4 --timeout 180
    build\\python.cmd scripts/run-clang-tidy.py --files src/pdf/error.cpp

Exit codes:
    0  all translation units analyzed cleanly with zero clang-tidy findings
    1  all translation units analyzed completely and at least one clang-tidy finding was reported
    2  incomplete analysis: missing/unreadable/malformed/stale compile database, missing clang-tidy.exe,
       worker crash, timeout, interrupt, or compiler error preventing analysis (takes precedence over 1)

Standard library only. Uses Win32 Job Objects (scripts/lib/proc_group.py) with CREATE_NO_WINDOW so child
process trees never flash windows or outlive timeouts/interrupts.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import ctypes
from dataclasses import dataclass
import importlib.util
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))
import lib.proc_group as proc_group

DEFAULT_DB = ROOT / "build" / "compile_commands.json"
DEFAULT_CONFIG = ROOT / ".clang-tidy"
DEFAULT_TIMEOUT_S = 600.0
MEMORY_RESERVE_MB = 2048
PER_WORKER_MB = 1536
RECOVERY_CMD = r".\build.cmd -Platform x64 -Configuration Debug -SkipTests"

# Matches MSVC-only flags stripped in .clangd before passing to clang-cl / clang-tidy.
STRIP_EXACT = frozenset({
    "/FS", "-FS",
    "/Zf", "-Zf",
    "/JMC", "-JMC", "/JMC-", "-JMC-",
    "/sdl", "-sdl", "/sdl-", "-sdl-",
    "/Gm", "-Gm", "/Gm-", "-Gm-",
    "/WX", "-WX",
    "/std:c++23", "-std:c++23",
    "/Yu", "/Yc", "/Fp",
})
STRIP_PREFIXES = (
    "/MP", "-MP",
    "/Fd", "-Fd",
    "/Yu", "-Yu",
    "/Yc", "-Yc",
    "/Fp", "-Fp",
    "/sourceDependencies", "-sourceDependencies",
    "/RTC", "-RTC",
    "/analyze", "-analyze",
    "/errorReport:", "-errorReport:",
    "/Qpar", "-Qpar",
    "/diagnostics:", "-diagnostics:",
    "/external:I", "-external:I",
    "/external:W", "-external:W",
    "/Fo", "-Fo",
)

DIAG_RE = re.compile(
    r"^(?P<path>(?:[A-Za-z]:)?[^:\n]+):(?P<line>\d+):(?P<col>\d+):\s+"
    r"(?P<sev>fatal error|error|warning):\s+(?P<msg>.+?)(?:\s+\[(?P<check>[^\]]+)\])?\s*$"
)


@dataclass(frozen=True)
class Diagnostic:
    path: str
    line: int
    col: int
    severity: str
    message: str
    check: str
    raw: str

    def dedup_key(self) -> tuple[str, int, int, str, str]:
        norm = os.path.normcase(os.path.normpath(self.path))
        return (norm, self.line, self.col, self.check, self.message)


@dataclass
class UnitResult:
    file: str
    findings: list[Diagnostic]
    compiler_errors: list[Diagnostic]
    exit_code: int
    failure_cause: str | None = None
    elapsed_s: float = 0.0
    raw_output: str = ""


def _load_gen_compile_commands():
    path = ROOT / "scripts" / "gen-compile-commands.py"
    spec = importlib.util.spec_from_file_location("recto_gen_compile_commands", path)
    if spec is None or spec.loader is None:
        return None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def free_memory_mb() -> int:
    """Return available physical RAM in MiB using stdlib only."""
    if os.name == "nt":
        class MEMORYSTATUSEX(ctypes.Structure):
            _fields_ = [
                ("dwLength", ctypes.c_ulong),
                ("dwMemoryLoad", ctypes.c_ulong),
                ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
            ]
        mem = MEMORYSTATUSEX()
        mem.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(mem)):
            return int(mem.ullAvailPhys // (1024 * 1024))
    else:
        meminfo = Path("/proc/meminfo")
        if meminfo.is_file():
            for line in meminfo.read_text(encoding="utf-8").splitlines():
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) // 1024
    return 8192


def compute_workers(
    requested_jobs: int = 0,
    *,
    jobs_env: str | None = None,
    avail_mb: int | None = None,
    cores: int | None = None,
) -> int:
    """Compute worker concurrency bounded by D00 T04 s3 compiler budget (reserve 2,048 MB, 1,536 MB/worker)."""
    logical = max(1, cores if cores is not None else (os.cpu_count() or 1))
    env_val = os.environ.get("RECTO_BUILD_JOBS") if jobs_env is None else jobs_env
    if env_val is not None and env_val.strip() != "":
        try:
            parsed = int(env_val.strip())
        except ValueError as exc:
            raise ValueError(f"Invalid RECTO_BUILD_JOBS={env_val!r}: expected integer 1..{logical}") from exc
        if parsed < 1 or parsed > logical:
            raise ValueError(f"Invalid RECTO_BUILD_JOBS={env_val!r}: expected integer 1..{logical}")
        return min(parsed, requested_jobs) if requested_jobs > 0 else parsed
    if requested_jobs > 0:
        return min(requested_jobs, logical)
    free_mb = free_memory_mb() if avail_mb is None else avail_mb
    usable = free_mb - MEMORY_RESERVE_MB
    if usable < PER_WORKER_MB:
        return 1
    return max(1, min(logical, usable // PER_WORKER_MB))


def find_vs_install() -> Path | None:
    env_vs = os.environ.get("RECTO_VS_INSTALL", "").strip()
    if env_vs:
        p = Path(env_vs)
        return p if p.is_dir() else None
    if os.name != "nt":
        return None
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.is_file():
        return None
    try:
        res = subprocess.run(
            [
                str(vswhere),
                "-version", "[18.0,19.0)",
                "-latest",
                "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                "-property", "installationPath",
            ],
            capture_output=True,
            text=True,
            timeout=15,
            creationflags=proc_group.CREATE_NO_WINDOW if os.name == "nt" else 0,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    out = res.stdout.strip()
    return Path(out) if res.returncode == 0 and out and Path(out).is_dir() else None


def find_clang_tidy() -> Path | None:
    """Locate clang-tidy.exe: RECTO_CLANG_TIDY override, then VS 18 LLVM tools (same order as build/clangd.cmd)."""
    override = os.environ.get("RECTO_CLANG_TIDY")
    if override is not None:
        p = Path(override.strip())
        return p if override.strip() and p.is_file() else None
    vs = find_vs_install()
    if vs is None:
        return None
    arch = os.environ.get("PROCESSOR_ARCHITECTURE", "").upper()
    candidates = []
    if arch == "ARM64":
        candidates.append(vs / "VC" / "Tools" / "Llvm" / "ARM64" / "bin" / "clang-tidy.exe")
    candidates.extend([
        vs / "VC" / "Tools" / "Llvm" / "x64" / "bin" / "clang-tidy.exe",
        vs / "VC" / "Tools" / "Llvm" / "ARM64" / "bin" / "clang-tidy.exe",
        vs / "VC" / "Tools" / "Llvm" / "bin" / "clang-tidy.exe",
    ])
    for cand in candidates:
        if cand.is_file():
            return cand
    return None


def split_windows_cmdline(cmd: str) -> list[str]:
    """Split a Windows compile_commands.json command string preserving backslashes inside quoted paths."""
    args: list[str] = []
    cur: list[str] = []
    in_quote = False
    i = 0
    n = len(cmd)
    while i < n:
        ch = cmd[i]
        if ch == "\\":
            bs = 0
            while i < n and cmd[i] == "\\":
                bs += 1
                i += 1
            if i < n and cmd[i] == '"':
                cur.append("\\" * (bs // 2))
                if bs % 2 == 1:
                    cur.append('"')
                else:
                    in_quote = not in_quote
                i += 1
            else:
                cur.append("\\" * bs)
        elif ch == '"':
            in_quote = not in_quote
            i += 1
        elif ch.isspace() and not in_quote:
            if cur:
                args.append("".join(cur))
                cur = []
            i += 1
        else:
            cur.append(ch)
            i += 1
    if cur:
        args.append("".join(cur))
    return args


def sanitize_arguments(args: list[str]) -> list[str]:
    """Translate an MSVC cl.exe compile command into clang-cl flags matching .clangd."""
    if not args:
        return args
    out: list[str] = []
    compiler = args[0]
    if os.path.basename(compiler).lower() in ("cl.exe", "cl"):
        out.append("clang-cl")
    else:
        out.append(compiler)

    has_std_preview = False
    has_ms_compat = False
    for tok in args[1:]:
        if tok in STRIP_EXACT:
            continue
        if any(tok.startswith(pref) for pref in STRIP_PREFIXES):
            continue
        if tok in ("/std:c++23preview", "-std:c++23preview"):
            has_std_preview = True
        if tok.startswith("-fms-compatibility-version="):
            has_ms_compat = True
        out.append(tok)

    insert_at = 1
    extras: list[str] = []
    if not has_std_preview:
        extras.append("/std:c++23preview")
    if not has_ms_compat:
        extras.append("-fms-compatibility-version=19.52")
    extras.append("-Wno-unknown-argument")
    return out[:insert_at] + extras + out[insert_at:]


def load_and_validate_db(
    db_path: Path,
    root: Path,
    *,
    verify_inventory: bool = True,
) -> tuple[list[dict] | None, str | None]:
    """Load compile_commands.json and validate schema + repository source inventory coverage."""
    if not db_path.is_file():
        return None, f"compile database not found: {db_path} (run: {RECOVERY_CMD})"
    try:
        raw = db_path.read_text(encoding="utf-8")
    except OSError as exc:
        return None, f"compile database is unreadable: {db_path} ({exc}; run: {RECOVERY_CMD})"
    try:
        data = json.loads(raw)
    except ValueError as exc:
        return None, f"compile database is malformed JSON: {db_path} ({exc}; run: {RECOVERY_CMD})"
    if not isinstance(data, list) or not data:
        return None, f"compile database is empty or not a JSON array: {db_path} (run: {RECOVERY_CMD})"
    for idx, entry in enumerate(data):
        if not isinstance(entry, dict):
            return None, f"compile database entry {idx} is not an object: {db_path} (run: {RECOVERY_CMD})"
        if not isinstance(entry.get("file"), str) or not entry["file"].strip():
            return None, f"compile database entry {idx} is missing 'file': {db_path} (run: {RECOVERY_CMD})"
        if not isinstance(entry.get("directory"), str) or not entry["directory"].strip():
            return None, f"compile database entry {idx} is missing 'directory': {db_path} (run: {RECOVERY_CMD})"
        has_cmd = isinstance(entry.get("command"), str) and entry["command"].strip()
        has_args = isinstance(entry.get("arguments"), list) and len(entry["arguments"]) > 0
        if not (has_cmd or has_args):
            return None, f"compile database entry {idx} is missing 'command'/'arguments': {db_path} (run: {RECOVERY_CMD})"

    if verify_inventory:
        gen_mod = _load_gen_compile_commands()
        if gen_mod is not None:
            ok, msg = gen_mod.check_database(db_path, root)
            if not ok:
                return None, f"compile database failed completeness check: {msg} (run: {RECOVERY_CMD})"
    return data, None


def write_sanitized_db(entries: list[dict], out_dir: Path) -> Path:
    sanitized: list[dict] = []
    for entry in entries:
        raw_args = entry.get("arguments")
        if isinstance(raw_args, list) and raw_args:
            args = [str(a) for a in raw_args]
        else:
            args = split_windows_cmdline(str(entry["command"]))
        sanitized.append({
            "directory": entry["directory"],
            "file": entry["file"],
            "arguments": sanitize_arguments(args),
        })
    target = out_dir / "compile_commands.json"
    target.write_text(json.dumps(sanitized, indent=2), encoding="utf-8")
    return target


def parse_diagnostics(output: str) -> tuple[list[Diagnostic], list[Diagnostic]]:
    """Split clang-tidy output into (tidy_findings, compiler_errors)."""
    findings: list[Diagnostic] = []
    compiler_errors: list[Diagnostic] = []
    for line in output.splitlines():
        m = DIAG_RE.match(line)
        if not m:
            continue
        sev = m.group("sev")
        check = (m.group("check") or "").strip()
        diag = Diagnostic(
            path=m.group("path"),
            line=int(m.group("line")),
            col=int(m.group("col")),
            severity=sev,
            message=m.group("msg").strip(),
            check=check,
            raw=line,
        )
        check_parts = [p.strip() for p in check.split(",") if p.strip()]
        is_tidy_check = bool(check_parts) and any(
            not p.startswith("clang-diagnostic-") and p != "-warnings-as-errors"
            for p in check_parts
        )
        if sev == "fatal error" or (sev == "error" and not is_tidy_check):
            compiler_errors.append(diag)
        elif is_tidy_check:
            findings.append(diag)
    return findings, compiler_errors


def run_one_unit(
    clang_tidy: Path,
    sanitized_db_dir: Path,
    config_path: Path,
    file_path: str,
    *,
    timeout_s: float,
    cancel_event: threading.Event,
    active_procs: set[proc_group.ManagedProcess],
    procs_lock: threading.Lock,
) -> UnitResult:
    if cancel_event.is_set():
        return UnitResult(file=file_path, findings=[], compiler_errors=[], exit_code=2, failure_cause="cancelled")
    cmd = [
        str(clang_tidy),
        "-p", str(sanitized_db_dir),
        "--config-file", str(config_path),
        "--quiet",
        file_path,
    ]
    t0 = time.perf_counter()
    try:
        managed = proc_group.spawn_managed_process(
            cmd,
            cwd=ROOT,
            capture_output=True,
        )
    except OSError as exc:
        return UnitResult(
            file=file_path,
            findings=[],
            compiler_errors=[],
            exit_code=2,
            failure_cause=f"failed to start clang-tidy: {exc}",
            elapsed_s=time.perf_counter() - t0,
        )
    with procs_lock:
        if cancel_event.is_set():
            managed.terminate_and_close()
            return UnitResult(file=file_path, findings=[], compiler_errors=[], exit_code=2, failure_cause="cancelled")
        active_procs.add(managed)
    try:
        try:
            out, err = managed.proc.communicate(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            out, err = managed.drain_after_terminate()
            combined = ((out or "") + "\n" + (err or "")).strip()
            findings, comp_errs = parse_diagnostics(combined)
            return UnitResult(
                file=file_path,
                findings=findings,
                compiler_errors=comp_errs,
                exit_code=2,
                failure_cause=f"timed out after {timeout_s:g}s",
                elapsed_s=time.perf_counter() - t0,
                raw_output=combined,
            )
        except BaseException:
            managed.drain_after_terminate()
            raise
        rc = managed.proc.returncode
        combined = ((out or "") + "\n" + (err or "")).strip()
    finally:
        with procs_lock:
            active_procs.discard(managed)
        managed.terminate_and_close()

    elapsed = time.perf_counter() - t0
    findings, comp_errs = parse_diagnostics(combined)
    if cancel_event.is_set():
        return UnitResult(
            file=file_path,
            findings=findings,
            compiler_errors=comp_errs,
            exit_code=2,
            failure_cause="cancelled",
            elapsed_s=elapsed,
            raw_output=combined,
        )
    if comp_errs:
        first = comp_errs[0]
        return UnitResult(
            file=file_path,
            findings=findings,
            compiler_errors=comp_errs,
            exit_code=2,
            failure_cause=f"compiler error prevented analysis: {first.path}:{first.line}: {first.message}",
            elapsed_s=elapsed,
            raw_output=combined,
        )
    if rc != 0 and not findings:
        detail = combined.splitlines()[-1] if combined.splitlines() else f"exit code {rc}"
        return UnitResult(
            file=file_path,
            findings=[],
            compiler_errors=[],
            exit_code=2,
            failure_cause=f"clang-tidy crashed/failed (exit {rc}): {detail}",
            elapsed_s=elapsed,
            raw_output=combined,
        )
    if rc not in (0, 1):
        detail = combined.splitlines()[-1] if combined.splitlines() else f"exit code {rc}"
        return UnitResult(
            file=file_path,
            findings=findings,
            compiler_errors=[],
            exit_code=2,
            failure_cause=f"clang-tidy abnormal exit ({rc}): {detail}",
            elapsed_s=elapsed,
            raw_output=combined,
        )
    return UnitResult(
        file=file_path,
        findings=findings,
        compiler_errors=[],
        exit_code=1 if findings else 0,
        failure_cause=None,
        elapsed_s=elapsed,
        raw_output=combined,
    )


def _match_requested_files(entries: list[dict], requested: list[str], root: Path) -> tuple[list[dict], list[str]]:
    by_norm: dict[str, dict] = {}
    for entry in entries:
        p = Path(entry["file"])
        if not p.is_absolute():
            p = (Path(entry["directory"]) / p).resolve()
        else:
            p = p.resolve()
        by_norm[os.path.normcase(str(p))] = entry
    selected: list[dict] = []
    missing: list[str] = []
    for req in requested:
        rp = Path(req)
        if not rp.is_absolute():
            rp = (root / rp).resolve()
        else:
            rp = rp.resolve()
        key = os.path.normcase(str(rp))
        if key in by_norm:
            selected.append(by_norm[key])
        else:
            missing.append(req)
    return selected, missing


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Run clang-tidy over Recto's compile_commands.json.")
    p.add_argument("--db", type=Path, default=DEFAULT_DB, help="path to compile_commands.json")
    p.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="path to .clang-tidy")
    p.add_argument("--root", type=Path, default=ROOT, help="repository root for inventory checks")
    p.add_argument("-j", "--jobs", type=int, default=0, help="parallel workers (0 = memory/core auto)")
    p.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_S, help="per-file timeout in seconds")
    p.add_argument("--files", nargs="*", help="optional subset of source files to analyze")
    p.add_argument("--skip-inventory-check", action="store_true",
                   help="skip gen-compile-commands.py source inventory check (unit test fixtures only)")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.timeout <= 0:
        print("run-clang-tidy: --timeout must be greater than 0", file=sys.stderr)
        return 2
    if args.jobs < 0:
        print("run-clang-tidy: --jobs must be >= 0", file=sys.stderr)
        return 2

    clang_tidy = find_clang_tidy()
    if clang_tidy is None:
        print(
            "run-clang-tidy: clang-tidy.exe not found; install Visual Studio component "
            "Microsoft.VisualStudio.Component.VC.Llvm.Clang",
            file=sys.stderr,
        )
        return 2

    if not args.config.is_file():
        print(f"run-clang-tidy: config file not found: {args.config}", file=sys.stderr)
        return 2

    entries, db_err = load_and_validate_db(
        args.db,
        args.root,
        verify_inventory=not args.skip_inventory_check,
    )
    if db_err is not None or entries is None:
        print(f"run-clang-tidy: {db_err}", file=sys.stderr)
        return 2

    if args.files:
        selected, missing = _match_requested_files(entries, args.files, args.root)
        if missing:
            print(
                f"run-clang-tidy: requested file(s) not in compile database: {', '.join(missing)}",
                file=sys.stderr,
            )
            return 2
    else:
        selected = entries

    try:
        workers = compute_workers(args.jobs)
    except ValueError as exc:
        print(f"run-clang-tidy: {exc}", file=sys.stderr)
        return 2
    workers = min(workers, max(1, len(selected)))

    t_start = time.perf_counter()
    cancel_event = threading.Event()
    active_procs: set[proc_group.ManagedProcess] = set()
    procs_lock = threading.Lock()

    def _handle_signal(_signum, _frame):
        cancel_event.set()
        with procs_lock:
            snapshot = list(active_procs)
        for mp in snapshot:
            mp.terminate_and_close()

    in_main_thread = threading.current_thread() is threading.main_thread()
    prev_int = signal.getsignal(signal.SIGINT) if in_main_thread else None
    prev_term = signal.getsignal(signal.SIGTERM) if (in_main_thread and hasattr(signal, "SIGTERM")) else None
    if in_main_thread:
        signal.signal(signal.SIGINT, _handle_signal)
        if prev_term is not None:
            signal.signal(signal.SIGTERM, _handle_signal)

    results: list[UnitResult] = []
    interrupted = False
    try:
        with tempfile.TemporaryDirectory(prefix="recto-clang-tidy-") as tmp:
            sanitized_dir = Path(tmp)
            write_sanitized_db(entries, sanitized_dir)
            with ThreadPoolExecutor(max_workers=workers) as pool:
                futs = {
                    pool.submit(
                        run_one_unit,
                        clang_tidy,
                        sanitized_dir,
                        args.config,
                        entry["file"],
                        timeout_s=args.timeout,
                        cancel_event=cancel_event,
                        active_procs=active_procs,
                        procs_lock=procs_lock,
                    ): entry["file"]
                    for entry in selected
                }
                for fut in as_completed(futs):
                    results.append(fut.result())
    except KeyboardInterrupt:
        interrupted = True
        cancel_event.set()
        with procs_lock:
            snapshot = list(active_procs)
        for mp in snapshot:
            mp.terminate_and_close()
    finally:
        if in_main_thread:
            if prev_int is not None:
                signal.signal(signal.SIGINT, prev_int)
            if prev_term is not None:
                signal.signal(signal.SIGTERM, prev_term)

    elapsed = time.perf_counter() - t_start

    dedup: dict[tuple[str, int, int, str, str], Diagnostic] = {}
    failures: list[tuple[str, str]] = []
    for r in results:
        for d in r.findings:
            key = d.dedup_key()
            if key not in dedup:
                dedup[key] = d
        if r.failure_cause is not None:
            failures.append((r.file, r.failure_cause))

    ordered_findings = sorted(dedup.values(), key=lambda d: (os.path.normcase(d.path), d.line, d.col, d.check))
    for d in ordered_findings:
        print(d.raw)

    if interrupted or cancel_event.is_set() or failures:
        if interrupted and not failures:
            failures.append(("<interrupted>", "interrupted by signal"))
        for fpath, cause in sorted(failures):
            print(f"run-clang-tidy: FAILED {fpath}: {cause}", file=sys.stderr)
        print(
            f"run-clang-tidy: INCOMPLETE ({len(failures)} failed unit(s), "
            f"{len(ordered_findings)} finding(s) collected across {len(results)}/{len(selected)} unit(s) "
            f"in {elapsed:.1f}s, {workers} worker(s))",
            file=sys.stderr,
        )
        return 2

    if ordered_findings:
        print(
            f"run-clang-tidy: {len(ordered_findings)} finding(s) across {len(selected)}/{len(selected)} "
            f"translation unit(s) in {elapsed:.1f}s ({workers} worker(s))",
            file=sys.stderr,
        )
        return 1

    print(
        f"run-clang-tidy: 0 findings across {len(selected)}/{len(selected)} "
        f"translation unit(s) in {elapsed:.1f}s ({workers} worker(s))"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
