#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 AnnsAnn
# SPDX-License-Identifier: LGPL-2.1-only

"""Run compile_like_murdock.py and keep detailed, streaming build results."""

import argparse
from contextlib import contextmanager
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time


STATUS_RE = re.compile(
    r"^(?P<app>\S+)\s+(?P<board>\S+)\s+"
    r"(?P<status>PASS|FAIL|SKIP)(?::\s*(?P<reason>.*?))?\s*$"
)
MISSING_APP_RE = re.compile(
    r"^(?P<app>\S+)\s+SKIP:\s*(?P<reason>Does not exists \(typo\?\))\s*$"
)
TERMINATION_GRACE_SECONDS = 5


def parse_status_line(line):
    """Return a build result parsed from compile_like_murdock.py output."""
    match = STATUS_RE.match(line)
    if match is not None:
        result = match.groupdict()
        result["reason"] = result["reason"] or ""
        return result

    match = MISSING_APP_RE.match(line)
    if match is not None:
        return {
            "app": match.group("app"),
            "board": "-",
            "status": "FAIL",
            "reason": "Application does not exist (typo?)",
        }
    return None


def safe_component(value):
    """Make a path component safe for a per-job log file."""
    return re.sub(r"[^A-Za-z0-9_.-]", "_", value)


def log_path(result_dir, result):
    """Return the per-job log path for a result."""
    app_parts = [
        safe_component(part)
        for part in Path(result["app"]).parts
        if part not in (Path(part).anchor, ".", "..")
    ]
    filename = "{}-{}.log".format(
        safe_component(result["board"]), safe_component(result["toolchain"])
    )
    return result_dir / "logs" / Path(*app_parts) / filename


def relative_link(result_dir, path):
    return path.relative_to(result_dir).as_posix()


def markdown_escape(value):
    return str(value).replace("|", "\\|").replace("\n", " ")


def result_table(results, result_dir, include_reason=True):
    if not results:
        return "None.\n"

    headings = ["Application", "Board", "Toolchain"]
    if include_reason:
        headings.append("Reason")
    headings.append("Log")
    lines = [
        "| " + " | ".join(headings) + " |",
        "| " + " | ".join("---" for _ in headings) + " |",
    ]
    for result in results:
        row = [result["app"], result["board"], result["toolchain"]]
        if include_reason:
            row.append(result["reason"])
        row.append("[output]({})".format(result["log"]))
        lines.append("| " + " | ".join(markdown_escape(cell) for cell in row) + " |")
    return "\n".join(lines) + "\n"


def write_reports(result_dir, metadata, results, output_log, trailing_lines):
    """Write machine-readable and human-readable final reports."""
    counts = {
        status: sum(result["status"] == status for result in results)
        for status in ("PASS", "FAIL", "SKIP")
    }
    report = {
        "metadata": metadata,
        "summary": {
            "passed": counts["PASS"],
            "failed": counts["FAIL"],
            "skipped": counts["SKIP"],
            "total": len(results),
        },
        "results": results,
        "full_log": relative_link(result_dir, output_log),
        "unmatched_output": "".join(trailing_lines),
    }
    with (result_dir / "report.json").open("w", encoding="utf-8") as report_file:
        json.dump(report, report_file, indent=2, sort_keys=True)
        report_file.write("\n")

    failed = [result for result in results if result["status"] == "FAIL"]
    skipped = [result for result in results if result["status"] == "SKIP"]
    passed = [result for result in results if result["status"] == "PASS"]
    runs = metadata.get(
        "runs",
        [
            {
                "toolchain": metadata.get("toolchain", "gnu"),
                "command": metadata["command"],
                "exit_code": metadata["compile_exit_code"],
            }
        ],
    )
    empty_runs = [run for run in runs if run.get("result_count") == 0]
    outcome = (
        "PASS"
        if metadata["compile_exit_code"] == 0
        and results
        and not failed
        and not empty_runs
        else "FAIL"
    )
    empty_run_names = ", ".join(run["toolchain"] for run in empty_runs) or "None"
    command_details = "<br>".join(
        "**{}{}**: `{}` (exit {})".format(
            "shard {} ".format(run["shard"]) if "shard" in run else "",
            run["toolchain"],
            " ".join(run["command"]),
            run["exit_code"],
        )
        for run in runs
    )

    lines = [
        "# RIOT Nix build report",
        "",
        "## Summary",
        "",
        "| Result | Count |",
        "| --- | ---: |",
        "| Passed | {} |".format(counts["PASS"]),
        "| Failed | {} |".format(counts["FAIL"]),
        "| Skipped | {} |".format(counts["SKIP"]),
        "| Total | {} |".format(len(results)),
        "",
        "**Overall result: {}**".format(outcome),
        "",
        "## Run information",
        "",
        "| Item | Value |",
        "| --- | --- |",
        "| Started (UTC) | {} |".format(metadata["started"]),
        "| Finished (UTC) | {} |".format(metadata["finished"]),
        "| Duration (seconds) | {:.3f} |".format(metadata["duration_seconds"]),
        "| Source commit | {} |".format(metadata["source_commit"]),
        "| Flake lock SHA-256 | {} |".format(metadata["flake_lock_sha256"]),
        "| Nix version | {} |".format(metadata["nix_version"]),
        "| Compile script exit code | {} |".format(metadata["compile_exit_code"]),
        "| Toolchain runs without results | {} |".format(empty_run_names),
        "| Compile commands | {} |".format(command_details),
        "| Complete output | [output.txt]({}) |".format(
            relative_link(result_dir, output_log)
        ),
        "| Machine-readable results | [report.json](report.json), "
        "[results.jsonl](results.jsonl) |",
        "",
        "## Failures",
        "",
        result_table(failed, result_dir),
        "## Skipped builds",
        "",
        result_table(skipped, result_dir),
        "## Successful builds",
        "",
        result_table(passed, result_dir, include_reason=False),
    ]
    if trailing_lines:
        lines.extend(
            [
                "## Output outside a build result",
                "",
                "See [output.txt]({}) for compiler or runner output that could not "
                "be assigned to an individual build.".format(
                    relative_link(result_dir, output_log)
                ),
                "",
            ]
        )
    (result_dir / "report.md").write_text("\n".join(lines), encoding="utf-8")
    return outcome


def command_output(command):
    try:
        return subprocess.run(
            command,
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=2,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError, subprocess.TimeoutExpired):
        return "unknown"


def sha256_file(path):
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except OSError:
        return "unknown"


def parse_shard(value):
    """Parse an INDEX/COUNT application shard specification."""
    try:
        index, count = (int(part) for part in value.split("/", 1))
    except (TypeError, ValueError):
        raise argparse.ArgumentTypeError("shard must use INDEX/COUNT") from None
    if index < 1 or count < 1 or index > count:
        raise argparse.ArgumentTypeError("shard requires 1 <= INDEX <= COUNT")
    return index, count


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--riot-dir", type=Path, default=Path.cwd())
    parser.add_argument("--result-dir", type=Path, required=True)
    parser.add_argument("--apps", nargs="+", default=["all"])
    parser.add_argument(
        "--boards",
        nargs="+",
        help="boards for every selected toolchain (default: all GNU boards and "
        "Murdock's LLVM board list)",
    )
    parser.add_argument("--toolchain", choices=("all", "gnu", "llvm"), default="all")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("JOBS", "4")))
    parser.add_argument(
        "--shard",
        type=parse_shard,
        metavar="INDEX/COUNT",
        help="build only this round-robin application shard",
    )
    parser.add_argument("--merge-reports", action="store_true")
    parser.add_argument("--shard-count", type=int, default=0)
    parser.add_argument(
        "--no-nightly",
        action="store_true",
        help="disable NIGHTLY=1 in compile_like_murdock.py",
    )
    return parser.parse_args()


def select_shard_applications(apps, shard, riot_dir, env):
    """Select a deterministic round-robin subset of applications."""
    if apps == ["all"]:
        apps = subprocess.run(
            ["make", "info-applications", "--no-print-directory"],
            cwd=riot_dir,
            env=env,
            check=True,
            stdout=subprocess.PIPE,
            text=True,
            timeout=120,
        ).stdout.split()
    index, count = shard
    selected = apps[index - 1 :: count]
    if not selected:
        raise ValueError("application shard {}/{} is empty".format(index, count))
    return selected


def murdock_llvm_boards(riot_dir, env):
    """Read the additional LLVM build board list from RIOT's .murdock file."""
    output = subprocess.run(
        [
            "bash",
            "-c",
            'source ./.murdock; printf "%s\\n" "$TEST_BOARDS_LLVM_COMPILE"',
        ],
        cwd=riot_dir,
        env=env,
        check=True,
        stdout=subprocess.PIPE,
        text=True,
    ).stdout
    boards = output.split()
    if not boards:
        raise RuntimeError("Murdock's LLVM board list is empty")
    return boards


def create_compile_runs(args, riot_dir, env):
    compile_script = riot_dir / "dist/tools/compile_test/compile_like_murdock.py"
    toolchains = ("gnu", "llvm") if args.toolchain == "all" else (args.toolchain,)
    llvm_boards = None
    runs = []
    for toolchain in toolchains:
        boards = args.boards
        if boards is None:
            if toolchain == "gnu":
                boards = ["all"]
            else:
                if llvm_boards is None:
                    llvm_boards = murdock_llvm_boards(riot_dir, env)
                boards = llvm_boards
        command = [
            sys.executable,
            "-u",
            str(compile_script),
            "--apps",
            *args.apps,
            "--boards",
            *boards,
            "--toolchain",
            toolchain,
            "--jobs",
            str(args.jobs),
            "--very-verbose",
            # Unlike the helper's default, Murdock still compiles applications
            # for boards with insufficient memory, using RIOTNOLINK=1.
            "--no-memory-check",
        ]
        if args.no_nightly or os.environ.get("NIGHTLY") == "0":
            command.append("--no-nightly")
        runs.append(
            {
                "toolchain": toolchain,
                "boards": boards,
                "command": command,
                "exit_code": None,
                "result_count": None,
            }
        )
    return runs


def terminate_process_group(process):
    """Terminate and reap a child process group with a bounded grace period."""
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.wait(timeout=TERMINATION_GRACE_SECONDS)
    except subprocess.TimeoutExpired:
        pass

    # The helper may have exited while a descendant kept running. Kill any
    # remaining group members as well, then reap the direct child.
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    return process.wait()


def execute_compile_run(run, riot_dir, env, result_dir, full_log, jsonl_log):
    """Execute one toolchain run and stream its results to disk."""
    results = []
    pending_lines = []
    returncode = None
    banner = "\n===== Murdock-style {} build =====\n".format(run["toolchain"])
    full_log.write(banner)
    full_log.flush()
    sys.stdout.write(banner)
    sys.stdout.flush()

    process = None
    try:
        process = subprocess.Popen(
            run["command"],
            cwd=riot_dir,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            bufsize=1,
            start_new_session=True,
        )
        for line in process.stdout:
            full_log.write(line)
            full_log.flush()
            sys.stdout.write(line)
            sys.stdout.flush()

            result = parse_status_line(line.rstrip("\n"))
            if result is None:
                pending_lines.append(line)
                continue

            result["toolchain"] = run["toolchain"]
            result["recorded_at"] = datetime.datetime.now(
                datetime.timezone.utc
            ).isoformat()
            job_log = log_path(result_dir, result)
            job_log.parent.mkdir(parents=True, exist_ok=True)
            job_log.write_text("".join(pending_lines + [line]), encoding="utf-8")
            result["log"] = relative_link(result_dir, job_log)
            results.append(result)
            jsonl_log.write(json.dumps(result, sort_keys=True) + "\n")
            jsonl_log.flush()
            pending_lines = []
        trailing_lines = pending_lines
    except KeyboardInterrupt:
        if process is not None:
            terminate_process_group(process)
        trailing_lines = pending_lines + [
            "\nBuild runner interrupted; terminating compile script.\n"
        ]
        returncode = 130
    except BaseException:
        if process is not None:
            terminate_process_group(process)
        raise
    finally:
        if process is not None:
            if returncode is None:
                returncode = process.wait()
            process.stdout.close()
    run["exit_code"] = returncode
    run["result_count"] = len(results)
    return results, trailing_lines


def merge_shard_reports(result_dir, shard_count):
    """Merge shard reports into one top-level report without rerunning builds."""
    reports = []
    missing_shards = []
    results = []
    runs = []
    output_log = result_dir / "output.txt"

    with output_log.open("w", encoding="utf-8") as combined_output:
        for index in range(1, shard_count + 1):
            shard_dir = result_dir / "shard-{}".format(index)
            report_path = shard_dir / "report.json"
            if not report_path.exists():
                missing_shards.append(index)
                continue
            report = json.loads(report_path.read_text(encoding="utf-8"))
            reports.append((index, report))
            combined_output.write("\n===== shard {} =====\n".format(index))
            shard_output = shard_dir / "output.txt"
            if shard_output.exists():
                with shard_output.open("r", encoding="utf-8") as source:
                    shutil.copyfileobj(source, combined_output)

            for result in report["results"]:
                result = dict(result)
                result["log"] = "shard-{}/{}".format(index, result["log"])
                result["shard"] = index
                results.append(result)
            for run in report["metadata"]["runs"]:
                run = dict(run)
                run["shard"] = index
                runs.append(run)

    for index in missing_shards:
        runs.append(
            {
                "toolchain": "not run",
                "boards": [],
                "command": ["shard did not produce a report"],
                "exit_code": 1,
                "result_count": 0,
                "shard": index,
            }
        )

    if reports:
        started = min(report["metadata"]["started"] for _, report in reports)
        finished = max(report["metadata"]["finished"] for _, report in reports)
        duration = (
            datetime.datetime.fromisoformat(finished)
            - datetime.datetime.fromisoformat(started)
        ).total_seconds()
    else:
        started = finished = datetime.datetime.now(datetime.timezone.utc).isoformat()
        duration = 0

    def unique_metadata(key):
        return ", ".join(
            sorted(
                {
                    str(report["metadata"].get(key, "unknown"))
                    for _, report in reports
                }
            )
        ) or "unknown"

    aggregate_returncode = next(
        (run["exit_code"] for run in runs if run["exit_code"] not in (None, 0)), 0
    )
    metadata = {
        "started": started,
        "finished": finished,
        "duration_seconds": duration,
        "source_commit": unique_metadata("source_commit"),
        "flake_lock_sha256": unique_metadata("flake_lock_sha256"),
        "nix_version": unique_metadata("nix_version"),
        "compile_exit_code": aggregate_returncode,
        "command": ["merge_shard_reports"],
        "runs": runs,
        "toolchain": "all",
        "jobs": sum(int(report["metadata"]["jobs"]) for _, report in reports),
        "riot_dir": unique_metadata("riot_dir"),
        "nix_flake": unique_metadata("nix_flake"),
        "missing_shards": missing_shards,
        "shards": [
            {"shard": index, "summary": report["summary"]}
            for index, report in reports
        ],
    }
    with (result_dir / "results.jsonl").open("w", encoding="utf-8") as results_log:
        for result in results:
            results_log.write(json.dumps(result, sort_keys=True) + "\n")
    trailing_lines = [
        "Shard {} did not produce a report.\n".format(index)
        for index in missing_shards
    ]
    outcome = write_reports(result_dir, metadata, results, output_log, trailing_lines)
    print("Merged report: {}".format(result_dir / "report.md"))
    return 0 if outcome == "PASS" and aggregate_returncode == 0 else 1


def create_build_environment(riot_dir):
    """Create the per-build environment from the outer Nix shell."""
    env = os.environ.copy()
    env["BUILD_IN_NIX"] = "1"
    env["NIX_CI_PROPAGATE_TEST_RESULT"] = "1"
    env["NIX_FLAKE"] = os.environ.get("NIX_FLAKE", str(riot_dir))
    env["PATH"] = str(riot_dir / "dist/nix/ci") + os.pathsep + env["PATH"]
    # The outer shell provides Python and Nix. Let each make invocation enter
    # the target-specific shell selected by RIOT's NIX_ENV rules instead of
    # treating the entire build as if it belonged in the default shell.
    env.pop("INSIDE_NIX", None)
    return env


def termination_handler(signum, frame):
    """Turn container termination into a handled build interruption."""
    raise KeyboardInterrupt


@contextmanager
def defer_termination():
    """Ignore further termination requests while reports are completed."""
    signals = (signal.SIGINT, signal.SIGTERM)
    previous_handlers = {item: signal.getsignal(item) for item in signals}
    for item in signals:
        signal.signal(item, signal.SIG_IGN)
    try:
        yield
    finally:
        for item, handler in previous_handlers.items():
            signal.signal(item, handler)


def main():
    args = parse_args()
    riot_dir = args.riot_dir.resolve()
    result_dir = args.result_dir.resolve()
    result_dir.mkdir(parents=True, exist_ok=True)
    if args.jobs < 1:
        raise ValueError("--jobs must be at least 1")
    if args.merge_reports:
        if args.shard_count < 1:
            raise ValueError("--merge-reports requires --shard-count")
        return merge_shard_reports(result_dir, args.shard_count)
    if args.shard_count:
        raise ValueError("--shard-count is only valid with --merge-reports")

    env = create_build_environment(riot_dir)
    if args.shard:
        args.apps = select_shard_applications(args.apps, args.shard, riot_dir, env)
    runs = create_compile_runs(args, riot_dir, env)

    started_monotonic = time.monotonic()
    started = datetime.datetime.now(datetime.timezone.utc)
    output_log = result_dir / "output.txt"
    results_log = result_dir / "results.jsonl"
    results = []
    trailing_lines = []
    signal.signal(signal.SIGTERM, termination_handler)

    interrupted = False
    try:
        with output_log.open("w", encoding="utf-8") as full_log, results_log.open(
            "w", encoding="utf-8"
        ) as jsonl_log:
            for run in runs:
                run_results, run_trailing = execute_compile_run(
                    run, riot_dir, env, result_dir, full_log, jsonl_log
                )
                results.extend(run_results)
                trailing_lines.extend(run_trailing)
                if run["exit_code"] == 130:
                    break
    except KeyboardInterrupt:
        interrupted = True
        trailing_lines.append("\nBuild runner interrupted between toolchain runs.\n")
    finally:
        # Once cleanup starts, do not let another SIGINT/SIGTERM interrupt the
        # final metadata collection and report writes.
        with defer_termination():
            aggregate_returncode = next(
                (
                    run["exit_code"]
                    for run in runs
                    if run["exit_code"] not in (None, 0)
                ),
                0,
            )
            if interrupted:
                aggregate_returncode = 130
            finished = datetime.datetime.now(datetime.timezone.utc)
            source_commit = os.environ.get("SOURCE_COMMIT") or command_output(
                ["git", "-C", str(riot_dir), "rev-parse", "HEAD"]
            )
            metadata = {
                "started": started.isoformat(),
                "finished": finished.isoformat(),
                "duration_seconds": time.monotonic() - started_monotonic,
                "source_commit": source_commit,
                "flake_lock_sha256": sha256_file(
                    Path(env["NIX_FLAKE"]) / "flake.lock"
                ),
                "nix_version": command_output(["nix", "--version"]),
                "compile_exit_code": aggregate_returncode,
                "command": runs[0]["command"],
                "runs": runs,
                "toolchain": args.toolchain,
                "jobs": args.jobs,
                "shard": "{}/{}".format(*args.shard) if args.shard else None,
                "riot_dir": str(riot_dir),
                "nix_flake": env["NIX_FLAKE"],
            }
            outcome = write_reports(
                result_dir, metadata, results, output_log, trailing_lines
            )
    print("\nDetailed report: {}".format(result_dir / "report.md"))
    print("Machine-readable report: {}".format(result_dir / "report.json"))
    return 0 if outcome == "PASS" and aggregate_returncode == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
