#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 AnnsAnn
# SPDX-License-Identifier: LGPL-2.1-only

import importlib.util
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest import mock


MODULE_PATH = Path(__file__).resolve().parents[1] / "run_murdock_builds.py"
SPEC = importlib.util.spec_from_file_location("run_murdock_builds", MODULE_PATH)
RUNNER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(RUNNER)


class ParseStatusLineTest(unittest.TestCase):
    def test_pass(self):
        self.assertEqual(
            RUNNER.parse_status_line(
                "examples/basic/hello-world             native64                PASS\n"
            ),
            {
                "app": "examples/basic/hello-world",
                "board": "native64",
                "status": "PASS",
                "reason": "",
            },
        )

    def test_failure_reason(self):
        result = RUNNER.parse_status_line(
            "tests/sys/shell native64 FAIL: Kconfig hash mismatch"
        )
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["reason"], "Kconfig hash mismatch")

    def test_skip_reason(self):
        result = RUNNER.parse_status_line(
            "tests/pkg/lwIP arduino-uno SKIP: Insufficient memory stored"
        )
        self.assertEqual(result["status"], "SKIP")
        self.assertEqual(result["reason"], "Insufficient memory stored")

    def test_missing_application_is_a_failure(self):
        result = RUNNER.parse_status_line(
            "/riot/tests/does-not-exist SKIP: Does not exists (typo?)"
        )
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["board"], "-")
        self.assertIn("does not exist", result["reason"])

    def test_compiler_output_is_not_a_result(self):
        self.assertIsNone(RUNNER.parse_status_line("main.c: error: expected ';'"))


class CompileRunTest(unittest.TestCase):
    def args(self, **overrides):
        values = {
            "apps": ["all"],
            "boards": None,
            "toolchain": "all",
            "jobs": 8,
            "no_nightly": False,
        }
        values.update(overrides)
        return SimpleNamespace(**values)

    @mock.patch.object(RUNNER, "murdock_llvm_boards", return_value=["native64"])
    def test_default_matches_gnu_and_murdock_llvm_matrix(self, llvm_boards):
        runs = RUNNER.create_compile_runs(self.args(), Path("/riot"), {})
        self.assertEqual([run["toolchain"] for run in runs], ["gnu", "llvm"])
        self.assertEqual(runs[0]["boards"], ["all"])
        self.assertEqual(runs[1]["boards"], ["native64"])
        for run in runs:
            self.assertIn("--no-memory-check", run["command"])
            self.assertEqual(run["command"][1], "-u")
            self.assertIsNone(run["exit_code"])
        llvm_boards.assert_called_once()

    def test_outer_nix_marker_is_cleared(self):
        with mock.patch.dict(
            RUNNER.os.environ,
            {"INSIDE_NIX": "1", "NIX_FLAKE": "/flake", "PATH": "/usr/bin"},
            clear=True,
        ):
            env = RUNNER.create_build_environment(Path("/riot"))
        self.assertNotIn("INSIDE_NIX", env)
        self.assertEqual(env["BUILD_IN_NIX"], "1")
        self.assertEqual(env["NIX_CI_PROPAGATE_TEST_RESULT"], "1")
        self.assertEqual(env["NIX_FLAKE"], "/flake")
        self.assertTrue(env["PATH"].startswith("/riot/dist/nix/ci:"))

    @mock.patch.object(RUNNER, "murdock_llvm_boards")
    def test_explicit_boards_are_shared(self, llvm_boards):
        runs = RUNNER.create_compile_runs(
            self.args(boards=["samr21-xpro"]), Path("/riot"), {}
        )
        self.assertEqual(runs[0]["boards"], ["samr21-xpro"])
        self.assertEqual(runs[1]["boards"], ["samr21-xpro"])
        llvm_boards.assert_not_called()


class ShardTest(unittest.TestCase):
    def test_parse_shard(self):
        self.assertEqual(RUNNER.parse_shard("3/16"), (3, 16))
        for value in ("1", "0/16", "17/16", "a/b"):
            with self.subTest(value=value), self.assertRaises(
                RUNNER.argparse.ArgumentTypeError
            ):
                RUNNER.parse_shard(value)

    @mock.patch.object(RUNNER.subprocess, "run")
    def test_applications_are_distributed_round_robin(self, run):
        run.return_value = SimpleNamespace(stdout="app1 app2 app3 app4")
        selected = RUNNER.select_shard_applications(
            ["all"], (2, 2), Path("/riot"), {}
        )
        self.assertEqual(selected, ["app2", "app4"])
        run.assert_called_once()

    @mock.patch.object(RUNNER.subprocess, "run")
    def test_explicit_applications_are_sharded_without_discovery(self, run):
        selected = RUNNER.select_shard_applications(
            ["app1", "app2", "app3"], (1, 2), Path("/riot"), {}
        )
        self.assertEqual(selected, ["app1", "app3"])
        run.assert_not_called()


class ExecuteRunTest(unittest.TestCase):
    def test_failure_output_is_kept_in_job_log(self):
        with tempfile.TemporaryDirectory() as temporary_dir:
            result_dir = Path(temporary_dir)
            run = {
                "toolchain": "gnu",
                "command": [
                    sys.executable,
                    "-c",
                    "print('compiler error'); "
                    "print('tests/sys/shell native64 FAIL'); "
                    "raise SystemExit(255)",
                ],
                "exit_code": None,
            }
            with (result_dir / "output.txt").open("w") as full_log, (
                result_dir / "results.jsonl"
            ).open("w") as jsonl_log:
                results, trailing = RUNNER.execute_compile_run(
                    run, result_dir, {}, result_dir, full_log, jsonl_log
                )

            self.assertEqual(run["exit_code"], 255)
            self.assertEqual(len(results), 1)
            self.assertEqual(results[0]["status"], "FAIL")
            self.assertEqual(trailing, [])
            job_log = result_dir / results[0]["log"]
            self.assertIn("compiler error", job_log.read_text())
            self.assertIn("FAIL", job_log.read_text())


class MergeReportTest(unittest.TestCase):
    def write_shard(self, result_dir, index):
        shard_dir = result_dir / "shard-{}".format(index)
        shard_dir.mkdir(parents=True)
        metadata = {
            "started": "2026-12-01T00:00:00+00:00",
            "finished": "2026-12-01T00:00:01+00:00",
            "duration_seconds": 1.0,
            "source_commit": "deadbeef",
            "flake_lock_sha256": "cafebabe",
            "nix_version": "nix (Nix) test",
            "compile_exit_code": 0,
            "command": ["run"],
            "runs": [
                {
                    "toolchain": "gnu",
                    "boards": ["native64"],
                    "command": ["run"],
                    "exit_code": 0,
                    "result_count": 1,
                }
            ],
            "toolchain": "gnu",
            "jobs": 8,
            "riot_dir": "/src/riot",
            "nix_flake": "/opt/riot-flake",
        }
        report = {
            "metadata": metadata,
            "summary": {"passed": 1, "failed": 0, "skipped": 0, "total": 1},
            "results": [
                {
                    "app": "app{}".format(index),
                    "board": "native64",
                    "toolchain": "gnu",
                    "status": "PASS",
                    "reason": "",
                    "log": "logs/job.log",
                }
            ],
        }
        (shard_dir / "report.json").write_text(json.dumps(report))
        (shard_dir / "output.txt").write_text("shard output\n")

    def test_merge_reports(self):
        with tempfile.TemporaryDirectory() as temporary_dir:
            result_dir = Path(temporary_dir)
            self.write_shard(result_dir, 1)
            self.write_shard(result_dir, 2)
            self.assertEqual(RUNNER.merge_shard_reports(result_dir, 2), 0)
            merged = json.loads((result_dir / "report.json").read_text())
            self.assertEqual(merged["summary"]["passed"], 2)
            self.assertEqual(merged["metadata"]["jobs"], 16)
            self.assertEqual(
                merged["results"][0]["log"], "shard-1/logs/job.log"
            )
            self.assertIn(
                "===== shard 2 =====", (result_dir / "output.txt").read_text()
            )

    def test_missing_shard_fails_merged_report(self):
        with tempfile.TemporaryDirectory() as temporary_dir:
            result_dir = Path(temporary_dir)
            self.write_shard(result_dir, 1)
            self.assertEqual(RUNNER.merge_shard_reports(result_dir, 2), 1)
            merged = json.loads((result_dir / "report.json").read_text())
            self.assertEqual(merged["metadata"]["missing_shards"], [2])


class TerminationTest(unittest.TestCase):
    def test_term_ignoring_child_is_killed_and_reaped(self):
        process = subprocess.Popen(
            [
                sys.executable,
                "-u",
                "-c",
                "import signal, time; "
                "signal.signal(signal.SIGTERM, signal.SIG_IGN); "
                "print('ready', flush=True); time.sleep(60)",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            start_new_session=True,
        )
        try:
            self.assertEqual(process.stdout.readline().strip(), "ready")
            with mock.patch.object(RUNNER, "TERMINATION_GRACE_SECONDS", 0.05):
                started = time.monotonic()
                returncode = RUNNER.terminate_process_group(process)
            self.assertEqual(returncode, -signal.SIGKILL)
            self.assertLess(time.monotonic() - started, 5)
            self.assertIsNotNone(process.poll())
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
            process.stdout.close()

    def test_termination_is_deferred_during_report_finalization(self):
        previous_term = signal.getsignal(signal.SIGTERM)
        previous_int = signal.getsignal(signal.SIGINT)
        with RUNNER.defer_termination():
            os.kill(os.getpid(), signal.SIGTERM)
            os.kill(os.getpid(), signal.SIGINT)
            self.assertEqual(signal.getsignal(signal.SIGTERM), signal.SIG_IGN)
            self.assertEqual(signal.getsignal(signal.SIGINT), signal.SIG_IGN)
        self.assertEqual(signal.getsignal(signal.SIGTERM), previous_term)
        self.assertEqual(signal.getsignal(signal.SIGINT), previous_int)


class MurdockNativeTest(unittest.TestCase):
    def test_native_test_failure_changes_compile_status(self):
        with tempfile.TemporaryDirectory() as temporary_dir:
            test_dir = Path(temporary_dir)
            (test_dir / "app").mkdir()
            fake_make = test_dir / "make"
            fake_make.write_text(
                "#!/bin/sh\n"
                "if [ \"$1\" = \"-Capp\" ] && [ \"$2\" = \"test\" ]; then\n"
                "    echo 'deliberate native test failure'\n"
                "    exit 1\n"
                "fi\n"
                "mkdir -p \"$BINDIR\"\n"
                "printf 'hash input\\n' > \"$BINDIR/test-input-hash.sha1\"\n"
                ": > \"$BINDIR/.test\"\n",
                encoding="utf-8",
            )
            fake_make.chmod(0o755)
            riot_dir = MODULE_PATH.parents[3]
            env = RUNNER.os.environ.copy()
            env.update(
                {
                    "PATH": "{}:{}{}".format(
                        test_dir,
                        riot_dir / "dist/nix/ci",
                        RUNNER.os.pathsep + env["PATH"],
                    ),
                    "MURDOCK": str(riot_dir / ".murdock"),
                    "RUN_TESTS": "0",
                    "NIX_CI_PROPAGATE_TEST_RESULT": "1",
                    "NIGHTLY": "0",
                    "JOBS": "1",
                }
            )
            completed = subprocess.run(
                ["bash", "-c", 'source "${MURDOCK}"; compile app native64:gnu'],
                cwd=test_dir,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            self.assertIn("deliberate native test failure", completed.stdout)
            self.assertEqual(completed.returncode, 1, completed.stdout)


class ReportTest(unittest.TestCase):
    def test_report_contains_all_results(self):
        with tempfile.TemporaryDirectory() as temporary_dir:
            result_dir = Path(temporary_dir)
            output_log = result_dir / "output.txt"
            output_log.write_text("complete output\n", encoding="utf-8")
            results = [
                {
                    "app": "examples/basic/hello-world",
                    "board": "native64",
                    "toolchain": "gnu",
                    "status": "PASS",
                    "reason": "",
                    "log": "logs/pass.log",
                },
                {
                    "app": "tests/sys/shell",
                    "board": "samr21-xpro",
                    "toolchain": "gnu",
                    "status": "FAIL",
                    "reason": "compiler error",
                    "log": "logs/fail.log",
                },
                {
                    "app": "tests/pkg/lwIP",
                    "board": "arduino-uno",
                    "toolchain": "gnu",
                    "status": "SKIP",
                    "reason": "Insufficient memory stored",
                    "log": "logs/skip.log",
                },
            ]
            metadata = {
                "started": "2026-12-01T00:00:00+00:00",
                "finished": "2026-12-01T00:00:01+00:00",
                "duration_seconds": 1.0,
                "source_commit": "deadbeef",
                "flake_lock_sha256": "cafebabe",
                "nix_version": "nix (Nix) test",
                "compile_exit_code": 255,
                "command": ["compile_like_murdock.py", "--apps", "all"],
            }

            outcome = RUNNER.write_reports(
                result_dir, metadata, results, output_log, ["runner output\n"]
            )

            self.assertEqual(outcome, "FAIL")
            report = json.loads((result_dir / "report.json").read_text())
            self.assertEqual(
                report["summary"],
                {"passed": 1, "failed": 1, "skipped": 1, "total": 3},
            )
            self.assertEqual(report["unmatched_output"], "runner output\n")
            markdown = (result_dir / "report.md").read_text()
            self.assertIn("**Overall result: FAIL**", markdown)
            self.assertIn("[output](logs/fail.log)", markdown)
            self.assertIn("Insufficient memory stored", markdown)
            self.assertIn("examples/basic/hello-world", markdown)

    def test_empty_toolchain_run_fails(self):
        with tempfile.TemporaryDirectory() as temporary_dir:
            result_dir = Path(temporary_dir)
            output_log = result_dir / "output.txt"
            output_log.write_text("", encoding="utf-8")
            metadata = {
                "started": "2026-12-01T00:00:00+00:00",
                "finished": "2026-12-01T00:00:01+00:00",
                "duration_seconds": 1.0,
                "source_commit": "deadbeef",
                "flake_lock_sha256": "cafebabe",
                "nix_version": "nix (Nix) test",
                "compile_exit_code": 0,
                "command": [],
                "runs": [
                    {
                        "toolchain": "gnu",
                        "command": [],
                        "exit_code": 0,
                        "result_count": 0,
                    }
                ],
            }
            outcome = RUNNER.write_reports(result_dir, metadata, [], output_log, [])
            self.assertEqual(outcome, "FAIL")
            self.assertIn(
                "Toolchain runs without results | gnu",
                (result_dir / "report.md").read_text(),
            )

    def test_log_path(self):
        result_dir = Path("/results")
        result = {
            "app": "examples/basic/hello-world",
            "board": "native64",
            "toolchain": "gnu",
        }
        self.assertEqual(
            RUNNER.log_path(result_dir, result),
            result_dir
            / "logs/examples/basic/hello-world/native64-gnu.log",
        )


if __name__ == "__main__":
    unittest.main()
