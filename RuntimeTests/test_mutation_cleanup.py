"""Exercise mutation_engine cleanup, quarantine and target adapters in-process."""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
from pathlib import Path
import subprocess
import tempfile
from typing import Sequence
import unittest

import check_mutations
import check_proxy_frame_mutations
import check_typed_uav_mutations
from mutation_engine import (
    MutationSpec,
    ProcessResult,
    ProcessTreeAdapter,
    ProxyFrameDllTarget,
    RuntimeTestsExeTarget,
    SuiteConfig,
    extract_receipt_exit_code,
    run_suite,
    unique_cases,
)


def _arg_value(command: Sequence[str], flag: str) -> str:
    index = list(command).index(flag)
    return command[index + 1]


class MutationEngineRuntimeExeTests(unittest.TestCase):
    def _make_fixture(self, root: Path):
        first = root / "first.cpp"
        second = root / "second.cpp"
        first_bytes = b"int alpha_one() { return 1; }\r\nint alpha_two() { return 2; }\r\n"
        second_bytes = b"int beta() { return 3; }\n"
        first.write_bytes(first_bytes)
        second.write_bytes(second_bytes)
        exe = root / "RuntimeTests.exe"
        exe.write_bytes(b"production-exe\n")
        target = RuntimeTestsExeTarget(
            root=root,
            exe=exe,
            build_command=("fixture-compiler", "-target:Build"),
            rebuild_command=("fixture-compiler", "-target:Rebuild"),
        )
        mutations = (
            MutationSpec("alpha--one", first, "return 1;", "return 10;"),
            MutationSpec("alpha--two", first, "return 2;", "return 20;"),
            MutationSpec("beta", second, "return 3;", "return 30;"),
        )
        config = SuiteConfig(
            root=root,
            output_dir=root / "evidence",
            target=target,
            mutations=mutations,
        )
        return config, target, {first: first_bytes, second: second_bytes}, exe

    def test_happy_path_deduplicates_baseline_and_restored_and_records_evidence(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, originals, exe = self._make_fixture(root)
            calls: list[tuple[tuple[str, ...], str]] = []

            def fake_executor(command, log_path: Path) -> ProcessResult:
                cmd = tuple(command)
                calls.append((cmd, log_path.name))
                if cmd in (target.build_command, target.rebuild_command):
                    is_mutated = any(path.read_bytes() != content for path, content in originals.items())
                    exe.write_bytes(b"mutant-exe\n" if is_mutated else b"production-exe\n")
                    log_path.write_text("compiled\n", encoding="utf-8")
                    return ProcessResult(0, "compiled\n")
                case = cmd[1]
                is_mutant = exe.read_bytes() == b"mutant-exe\n"
                exit_code = 1 if is_mutant else 0
                output = f"RUN {case}\n{'FAIL' if is_mutant else 'PASS'}\n"
                log_path.write_text(output, encoding="utf-8")
                return ProcessResult(exit_code, output)

            with contextlib.redirect_stdout(io.StringIO()):
                evidence = run_suite(config, executor=fake_executor)

            self.assertEqual(
                [name for _, name in calls],
                [
                    "alpha-baseline.log",
                    "beta-baseline.log",
                    "alpha--one-build.log",
                    "alpha--one-mutant.log",
                    "alpha--two-build.log",
                    "alpha--two-mutant.log",
                    "beta-build.log",
                    "beta-mutant.log",
                    "restored-build.log",
                    "alpha-restored.log",
                    "beta-restored.log",
                ],
            )
            self.assertEqual(
                [cmd for cmd, name in calls if name.endswith("build.log")],
                [
                    target.build_command,
                    target.build_command,
                    target.build_command,
                    target.rebuild_command,
                ],
            )
            for path, content in originals.items():
                self.assertEqual(path.read_bytes(), content)
            self.assertEqual(exe.read_bytes(), b"production-exe\n")

            recorded = json.loads((config.output_dir / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(recorded, evidence)
            self.assertEqual(len(recorded), 3)
            self.assertEqual([entry["case"] for entry in recorded], ["alpha", "alpha", "beta"])
            self.assertEqual([entry["mutation"] for entry in recorded], ["alpha--one", "alpha--two", "beta"])
            for entry in recorded:
                self.assertTrue(entry["detected"])
                self.assertEqual(entry["baseline_exit"], 0)
                self.assertEqual(entry["mutant_exit"], 1)
                self.assertNotEqual(entry["original_sha256"], entry["mutant_sha256"])
            first_path = next(iter(originals))
            self.assertEqual(recorded[0]["original_sha256"], hashlib.sha256(originals[first_path]).hexdigest())

    def test_undetected_mutation_and_missing_run_marker_restore_production(self):
        for mode, mutant_result in (
            ("unexpected-pass", ProcessResult(0, "RUN alpha\nPASS\n")),
            ("missing-run-marker", ProcessResult(1, "unexpected early exit\n")),
        ):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                config, target, originals, exe = self._make_fixture(root)
                rebuilds = 0

                def fake_executor(command, log_path: Path) -> ProcessResult:
                    nonlocal rebuilds
                    cmd = tuple(command)
                    if cmd == target.build_command:
                        exe.write_bytes(b"mutant-exe\n")
                        return ProcessResult(0, "")
                    if cmd == target.rebuild_command:
                        rebuilds += 1
                        exe.write_bytes(b"production-exe\n")
                        return ProcessResult(0, "")
                    if exe.read_bytes() == b"mutant-exe\n":
                        return mutant_result
                    return ProcessResult(0, f"RUN {cmd[1]}\nPASS\n")

                with self.assertRaisesRegex(RuntimeError, "Regression check did not detect mutation: alpha--one"):
                    run_suite(config, executor=fake_executor)

                self.assertEqual(rebuilds, 1)
                for path, content in originals.items():
                    self.assertEqual(path.read_bytes(), content)
                self.assertEqual(exe.read_bytes(), b"production-exe\n")

    def test_failed_mutant_build_restores_production_binary(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, originals, exe = self._make_fixture(root)
            rebuilds = 0

            def fake_executor(command, log_path: Path) -> ProcessResult:
                nonlocal rebuilds
                cmd = tuple(command)
                if cmd == target.build_command:
                    exe.write_bytes(b"broken-mutant-exe\n")
                    return ProcessResult(7, "compiler error\n")
                if cmd == target.rebuild_command:
                    rebuilds += 1
                    exe.write_bytes(b"production-exe\n")
                    return ProcessResult(0, "")
                return ProcessResult(0, f"RUN {cmd[1]}\nPASS\n")

            with self.assertRaisesRegex(RuntimeError, "Mutation must compile successfully: alpha--one"):
                run_suite(config, executor=fake_executor)

            self.assertEqual(rebuilds, 1)
            for path, content in originals.items():
                self.assertEqual(path.read_bytes(), content)
            self.assertEqual(exe.read_bytes(), b"production-exe\n")

    def test_timed_out_mutant_build_retains_partial_log_and_restores_production(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, originals, exe = self._make_fixture(root)
            timeout_error = subprocess.TimeoutExpired(
                list(target.build_command),
                300,
                output=b"partial stdout\n",
                stderr=b"partial stderr\n",
            )
            rebuilds = 0

            def fake_runner(command, *, cwd, capture_output, timeout):
                nonlocal rebuilds
                self.assertEqual(cwd, root)
                self.assertTrue(capture_output)
                self.assertEqual(timeout, config.timeout)
                cmd = tuple(command)
                if cmd == target.build_command:
                    exe.write_bytes(b"mutant-exe\n")
                    raise timeout_error
                if cmd == target.rebuild_command:
                    rebuilds += 1
                    exe.write_bytes(b"production-exe\n")
                    return subprocess.CompletedProcess(command, 0, b"rebuilt\n", b"")
                return subprocess.CompletedProcess(command, 0, f"RUN {cmd[1]}\n".encode(), b"")

            adapter = ProcessTreeAdapter(cwd=root, timeout=config.timeout, runner=fake_runner)
            with self.assertRaises(subprocess.TimeoutExpired) as raised:
                run_suite(config, executor=adapter)

            self.assertIs(raised.exception, timeout_error)
            self.assertEqual(rebuilds, 1)
            self.assertEqual(
                (config.output_dir / "alpha--one-build.log").read_bytes(),
                b"partial stdout\npartial stderr\n",
            )
            for path, content in originals.items():
                self.assertEqual(path.read_bytes(), content)
            self.assertEqual(exe.read_bytes(), b"production-exe\n")

    def test_unwritable_timeout_log_preserves_unsafe_cleanup_marker_and_quarantines(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, originals, exe = self._make_fixture(root)
            timeout_error = subprocess.TimeoutExpired(
                list(target.build_command),
                300,
                output=b"partial build\n",
            )
            timeout_error.process_tree_cleanup_failed = True
            rebuilds = 0

            def fake_runner(command, *, cwd, capture_output, timeout):
                nonlocal rebuilds
                del cwd, capture_output, timeout
                cmd = tuple(command)
                if cmd == target.build_command:
                    exe.write_bytes(b"mutant-exe\n")
                    # Occupying the log path with a directory causes a real OSError on write_bytes.
                    (config.output_dir / "alpha--one-build.log").mkdir()
                    raise timeout_error
                if cmd == target.rebuild_command:
                    rebuilds += 1
                    return subprocess.CompletedProcess(command, 0, b"", b"")
                return subprocess.CompletedProcess(command, 0, f"RUN {cmd[1]}\n".encode(), b"")

            adapter = ProcessTreeAdapter(cwd=root, timeout=config.timeout, runner=fake_runner)
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                with self.assertRaises(subprocess.TimeoutExpired) as raised:
                    run_suite(config, executor=adapter)

            self.assertIs(raised.exception, timeout_error)
            self.assertTrue(getattr(raised.exception, "process_tree_cleanup_failed", False))
            self.assertEqual(rebuilds, 0, "must refuse to rebuild after unsafe process-tree cleanup")
            self.assertFalse(exe.exists(), "untrusted executable must be quarantined")
            for path, content in originals.items():
                self.assertEqual(path.read_bytes(), content)
            self.assertIn("Unable to retain partial timeout log:", stderr.getvalue())
            self.assertIn("Production binary quarantined after cleanup failure:", stderr.getvalue())

    def test_failed_restoration_quarantines_exe_and_preserves_original_error(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, originals, exe = self._make_fixture(root)

            def fake_executor(command, log_path: Path) -> ProcessResult:
                cmd = tuple(command)
                if cmd == target.build_command:
                    exe.write_bytes(b"mutant-exe\n")
                    return ProcessResult(0, "")
                if cmd == target.rebuild_command:
                    exe.write_bytes(b"incomplete-exe\n")
                    return ProcessResult(8, "rebuild failed\n")
                return ProcessResult(0, f"RUN {cmd[1]}\nPASS\n")

            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                with self.assertRaisesRegex(RuntimeError, "Regression check did not detect mutation: alpha--one"):
                    run_suite(config, executor=fake_executor)

            self.assertFalse(exe.exists(), "failed restoration must quarantine executable")
            for path, content in originals.items():
                self.assertEqual(path.read_bytes(), content)
            self.assertIn("Restored production source did not build", stderr.getvalue())

    def test_failed_restoration_after_detected_mutations_raises_and_quarantines(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, originals, exe = self._make_fixture(root)

            def fake_executor(command, log_path: Path) -> ProcessResult:
                cmd = tuple(command)
                if cmd == target.build_command:
                    exe.write_bytes(b"mutant-exe\n")
                    return ProcessResult(0, "")
                if cmd == target.rebuild_command:
                    exe.write_bytes(b"broken-production\n")
                    return ProcessResult(8, "rebuild failed\n")
                if exe.read_bytes() == b"mutant-exe\n":
                    return ProcessResult(1, f"RUN {cmd[1]}\nFAIL\n")
                return ProcessResult(0, f"RUN {cmd[1]}\nPASS\n")

            with contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(RuntimeError, "Restored production source did not build"):
                    run_suite(config, executor=fake_executor)

            self.assertFalse(exe.exists(), "failed restoration must quarantine executable")
            for path, content in originals.items():
                self.assertEqual(path.read_bytes(), content)


class MutationEngineProxyFrameTests(unittest.TestCase):
    def _make_fixture(self, root: Path):
        source = root / "HackerDXGI.cpp"
        original_bytes = (
            b"void HackerSwapChain::RunPre() {\r\n"
            b"\tRunFrameActions();\r\n"
            b"}\r\n"
            b"STDMETHODIMP HackerSwapChain::Present() {\r\n"
            b"\tif (proxy_frame_chain || mProxyFramesActive.load()) return S_OK;\r\n"
            b"}\r\n"
            b"STDMETHODIMP HackerSwapChain::GetBuffer() { return S_OK; }\r\n"
            b"STDMETHODIMP HackerSwapChain::Present1() {\r\n"
            b"\tif (proxy_frame_chain || mProxyFramesActive.load()) return S_OK;\r\n"
            b"}\r\n"
            b"STDMETHODIMP_(BOOL) HackerSwapChain::IsTemporaryMonoSupported() { return FALSE; }\r\n"
        )
        source.write_bytes(original_bytes)
        dll = root / "x64" / "Release" / "d3d11.dll"
        dll.parent.mkdir(parents=True)
        dll.write_bytes(b"production-dll\n")
        test_exe = root / "ProxyFrameTests.exe"
        fixture_dll = root / "FrameProxyFixture.dll"
        target = ProxyFrameDllTarget(
            root=root,
            dll=dll,
            test_exe=test_exe,
            fixture_dll=fixture_dll,
            build_command=("fixture-msbuild", "DirectX11/DirectX11.vcxproj", "-target:Build"),
            rebuild_command=("fixture-msbuild", "DirectX11/DirectX11.vcxproj", "-target:Rebuild"),
        )
        mutations = (
            MutationSpec(
                "flow--pre",
                source,
                "\tRunFrameActions();",
                "\t// Deliberate break: omit pre commands.",
            ),
            MutationSpec(
                "flow--duplicate",
                source,
                "if (proxy_frame_chain || mProxyFramesActive.load())",
                "if (!proxy_frame_chain && !mProxyFramesActive.load())",
                scope_start="STDMETHODIMP HackerSwapChain::Present(",
                scope_end="HackerSwapChain::GetBuffer(",
            ),
            MutationSpec(
                "flow1--duplicate",
                source,
                "if (proxy_frame_chain || mProxyFramesActive.load())",
                "if (!proxy_frame_chain && !mProxyFramesActive.load())",
                scope_start="STDMETHODIMP HackerSwapChain::Present1(",
                scope_end="HackerSwapChain::IsTemporaryMonoSupported(",
            ),
        )
        config = SuiteConfig(
            root=root,
            output_dir=root / "proxy-frame-mutations",
            target=target,
            mutations=mutations,
            extra_cases=("controls1",),
            exist_ok=False,
        )
        return config, target, source, original_bytes, dll

    def test_happy_path_scoped_mutations_deduplication_and_receipt_schemas(self):
        for schema in ("unified", "legacy"):
            with self.subTest(schema=schema), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                config, target, source, original_bytes, dll = self._make_fixture(root)
                calls: list[tuple[tuple[str, ...], str]] = []
                seen_mutated_sources: dict[str, str] = {}

                def fake_executor(command, log_path: Path) -> ProcessResult:
                    cmd = tuple(command)
                    calls.append((cmd, log_path.name))
                    if cmd == target.build_command:
                        text = source.read_text(encoding="utf-8")
                        seen_mutated_sources[log_path.name] = text
                        dll.write_bytes(b"mutant-dll\n")
                        return ProcessResult(0, "built mutant dll\n")
                    if cmd == target.rebuild_command:
                        dll.write_bytes(b"production-dll\n")
                        return ProcessResult(0, "rebuilt production dll\n")

                    case = _arg_value(cmd, "--case")
                    case_output = Path(_arg_value(cmd, "--output"))
                    case_output.mkdir(parents=True, exist_ok=False)
                    self.assertEqual(_arg_value(cmd, "--dll"), str(dll))
                    self.assertEqual(_arg_value(cmd, "--exe"), str(target.test_exe))
                    self.assertEqual(_arg_value(cmd, "--fixture"), str(target.fixture_dll))

                    is_mutant = dll.read_bytes() == b"mutant-dll\n"
                    exit_code = 1 if is_mutant else 0
                    if schema == "unified":
                        payload = {
                            "inputs": {"dll": {"path": str(dll), "sha256": "fixture"}},
                            "cases": [{"case": case, "passed": not is_mutant, "exit_code": exit_code}],
                        }
                    else:
                        payload = {"case": case, "passed": not is_mutant, "exit_code": exit_code}
                    (case_output / "results.json").write_text(json.dumps(payload), encoding="utf-8")
                    output = f"FAIL: {case} assertion\n" if is_mutant else f"PASS proxy frame actions {case}\n"
                    return ProcessResult(exit_code, output)

                with contextlib.redirect_stdout(io.StringIO()):
                    evidence = run_suite(config, executor=fake_executor)

                self.assertEqual(
                    [name for _, name in calls],
                    [
                        "flow-baseline.log",
                        "flow1-baseline.log",
                        "controls1-baseline.log",
                        "flow--pre-build.log",
                        "flow--pre-mutant.log",
                        "flow--duplicate-build.log",
                        "flow--duplicate-mutant.log",
                        "flow1--duplicate-build.log",
                        "flow1--duplicate-mutant.log",
                        "restored-build.log",
                        "flow-restored.log",
                        "flow1-restored.log",
                        "controls1-restored.log",
                    ],
                )
                # Confirm scoped Present/Present1 replacements mutated only their own function.
                present_only = seen_mutated_sources["flow--duplicate-build.log"]
                self.assertEqual(present_only.count("if (!proxy_frame_chain && !mProxyFramesActive.load())"), 1)
                self.assertEqual(present_only.count("if (proxy_frame_chain || mProxyFramesActive.load())"), 1)
                self.assertLess(
                    present_only.index("if (!proxy_frame_chain"),
                    present_only.index("HackerSwapChain::GetBuffer("),
                )
                present1_only = seen_mutated_sources["flow1--duplicate-build.log"]
                self.assertEqual(present1_only.count("if (!proxy_frame_chain && !mProxyFramesActive.load())"), 1)
                self.assertEqual(present1_only.count("if (proxy_frame_chain || mProxyFramesActive.load())"), 1)
                self.assertGreater(
                    present1_only.index("if (!proxy_frame_chain"),
                    present1_only.index("HackerSwapChain::Present1("),
                )

                self.assertEqual(source.read_bytes(), original_bytes)
                self.assertEqual(dll.read_bytes(), b"production-dll\n")
                recorded = json.loads((config.output_dir / "results.json").read_text(encoding="utf-8"))
                self.assertEqual(recorded, evidence)
                self.assertEqual(
                    [(entry["case"], entry["mutation"], entry["mutant_exit"]) for entry in recorded],
                    [("flow", "flow--pre", 1), ("flow", "flow--duplicate", 1), ("flow1", "flow1--duplicate", 1)],
                )

    def test_invalid_detection_outcomes_restore_d3d11_dll(self):
        scenarios = (
            ("unexpected-pass", 0, {"cases": [{"case": "flow", "exit_code": 0}]}, "PASS\n"),
            ("crash-exit-code", 1, {"cases": [{"case": "flow", "exit_code": 3221225477}]}, "FAIL: crash\n"),
            ("missing-fail-marker", 1, {"cases": [{"case": "flow", "exit_code": 1}]}, "generic error\n"),
            ("wrong-case-receipt", 1, {"cases": [{"case": "controls", "exit_code": 1}]}, "FAIL: wrong\n"),
            ("missing-receipt", 1, None, "FAIL: no receipt\n"),
        )
        for label, runner_rc, receipt, output in scenarios:
            with self.subTest(label=label), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                config, target, source, original_bytes, dll = self._make_fixture(root)
                rebuilds = 0

                def fake_executor(command, log_path: Path) -> ProcessResult:
                    nonlocal rebuilds
                    cmd = tuple(command)
                    if cmd == target.build_command:
                        dll.write_bytes(b"mutant-dll\n")
                        return ProcessResult(0, "")
                    if cmd == target.rebuild_command:
                        rebuilds += 1
                        dll.write_bytes(b"production-dll\n")
                        return ProcessResult(0, "")
                    case_output = Path(_arg_value(cmd, "--output"))
                    case_output.mkdir(parents=True, exist_ok=False)
                    if dll.read_bytes() == b"mutant-dll\n":
                        if receipt is not None:
                            (case_output / "results.json").write_text(json.dumps(receipt), encoding="utf-8")
                        return ProcessResult(runner_rc, output)
                    return ProcessResult(0, "PASS proxy frame actions\n")

                with self.assertRaisesRegex(RuntimeError, "Behavioral assertion must detect mutation: flow--pre"):
                    run_suite(config, executor=fake_executor)

                self.assertEqual(rebuilds, 1)
                self.assertEqual(source.read_bytes(), original_bytes)
                self.assertEqual(dll.read_bytes(), b"production-dll\n")

    def test_failed_and_timed_out_mutant_builds_restore_d3d11_dll(self):
        for mode in ("build-fails", "build-times-out"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                config, target, source, original_bytes, dll = self._make_fixture(root)
                timeout_error = subprocess.TimeoutExpired(
                    list(target.build_command),
                    300,
                    output=b"partial dll build\n",
                )
                rebuilds = 0

                def fake_runner(command, *, cwd, capture_output, timeout):
                    nonlocal rebuilds
                    del cwd, capture_output, timeout
                    cmd = tuple(command)
                    if cmd == target.build_command:
                        dll.write_bytes(b"mutant-dll\n")
                        if mode == "build-times-out":
                            raise timeout_error
                        return subprocess.CompletedProcess(command, 7, b"compile error\n", b"")
                    if cmd == target.rebuild_command:
                        rebuilds += 1
                        dll.write_bytes(b"production-dll\n")
                        return subprocess.CompletedProcess(command, 0, b"", b"")
                    return subprocess.CompletedProcess(command, 0, b"PASS proxy frame actions\n", b"")

                adapter = ProcessTreeAdapter(cwd=root, timeout=config.timeout, runner=fake_runner)
                if mode == "build-times-out":
                    with self.assertRaises(subprocess.TimeoutExpired) as raised:
                        run_suite(config, executor=adapter)
                    self.assertIs(raised.exception, timeout_error)
                    self.assertEqual(
                        (config.output_dir / "flow--pre-build.log").read_bytes(),
                        b"partial dll build\n",
                    )
                else:
                    with self.assertRaisesRegex(RuntimeError, "Mutation must compile successfully: flow--pre"):
                        run_suite(config, executor=adapter)

                self.assertEqual(rebuilds, 1)
                self.assertEqual(source.read_bytes(), original_bytes)
                self.assertEqual(dll.read_bytes(), b"production-dll\n")

    def test_failed_restoration_and_unsafe_timeout_quarantine_d3d11_dll(self):
        with self.subTest(mode="restoration-rebuild-fails"), tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, source, original_bytes, dll = self._make_fixture(root)

            def fake_executor(command, log_path: Path) -> ProcessResult:
                cmd = tuple(command)
                if cmd == target.build_command:
                    dll.write_bytes(b"mutant-dll\n")
                    return ProcessResult(0, "")
                if cmd == target.rebuild_command:
                    dll.write_bytes(b"incomplete-dll\n")
                    return ProcessResult(9, "rebuild failed\n")
                case_output = Path(_arg_value(cmd, "--output"))
                case_output.mkdir(parents=True, exist_ok=False)
                if dll.read_bytes() == b"mutant-dll\n":
                    (case_output / "results.json").write_text(
                        json.dumps({"cases": [{"case": "flow", "exit_code": 0}]}),
                        encoding="utf-8",
                    )
                    return ProcessResult(0, "PASS\n")
                return ProcessResult(0, "PASS\n")

            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                with self.assertRaisesRegex(RuntimeError, "Behavioral assertion must detect mutation: flow--pre"):
                    run_suite(config, executor=fake_executor)

            self.assertFalse(dll.exists(), "failed restoration must quarantine d3d11.dll")
            self.assertEqual(source.read_bytes(), original_bytes)

        with self.subTest(mode="unsafe-timeout-unwritable-log"), tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, source, original_bytes, dll = self._make_fixture(root)
            timeout_error = subprocess.TimeoutExpired(
                list(target.build_command),
                300,
                output=b"stalled link\n",
            )
            timeout_error.process_tree_cleanup_failed = True
            rebuilds = 0

            def fake_runner(command, *, cwd, capture_output, timeout):
                nonlocal rebuilds
                del cwd, capture_output, timeout
                cmd = tuple(command)
                if cmd == target.build_command:
                    dll.write_bytes(b"mutant-dll\n")
                    (config.output_dir / "flow--pre-build.log").mkdir()
                    raise timeout_error
                if cmd == target.rebuild_command:
                    rebuilds += 1
                    return subprocess.CompletedProcess(command, 0, b"", b"")
                return subprocess.CompletedProcess(command, 0, b"PASS\n", b"")

            adapter = ProcessTreeAdapter(cwd=root, timeout=config.timeout, runner=fake_runner)
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                with self.assertRaises(subprocess.TimeoutExpired) as raised:
                    run_suite(config, executor=adapter)

            self.assertIs(raised.exception, timeout_error)
            self.assertTrue(getattr(raised.exception, "process_tree_cleanup_failed", False))
            self.assertEqual(rebuilds, 0)
            self.assertFalse(dll.exists(), "unsafe cleanup must quarantine d3d11.dll")
            self.assertEqual(source.read_bytes(), original_bytes)

        with self.subTest(mode="restored-case-fails"), tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            config, target, source, original_bytes, dll = self._make_fixture(root)
            rebuilt = False

            def fake_executor(command, log_path: Path) -> ProcessResult:
                nonlocal rebuilt
                cmd = tuple(command)
                if cmd == target.build_command:
                    dll.write_bytes(b"mutant-dll\n")
                    return ProcessResult(0, "")
                if cmd == target.rebuild_command:
                    rebuilt = True
                    dll.write_bytes(b"production-dll\n")
                    return ProcessResult(0, "")
                case = _arg_value(cmd, "--case")
                case_output = Path(_arg_value(cmd, "--output"))
                case_output.mkdir(parents=True, exist_ok=False)
                if dll.read_bytes() == b"mutant-dll\n":
                    (case_output / "results.json").write_text(
                        json.dumps({"cases": [{"case": case, "exit_code": 1}]}),
                        encoding="utf-8",
                    )
                    return ProcessResult(1, f"FAIL: {case}\n")
                if rebuilt and case == "controls1":
                    return ProcessResult(1, "FAIL: restored controls1\n")
                return ProcessResult(0, "PASS\n")

            with contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(RuntimeError, "Restored production behavior failed: controls1"):
                    run_suite(config, executor=fake_executor)

            self.assertFalse(dll.exists(), "failed restored verification must quarantine d3d11.dll")
            self.assertEqual(source.read_bytes(), original_bytes)


class MutationSpecAndCatalogTests(unittest.TestCase):
    def test_single_match_enforced_before_modifying_files(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            source = root / "sample.cpp"
            original = b"void a() { dup(); }\nvoid b() { dup(); }\n"
            source.write_bytes(original)
            exe = root / "RuntimeTests.exe"
            exe.write_bytes(b"production\n")
            target = RuntimeTestsExeTarget(
                root=root,
                exe=exe,
                build_command=("build",),
                rebuild_command=("rebuild",),
            )
            invocations: list[tuple[str, ...]] = []

            def fail_if_called(command, log_path: Path) -> ProcessResult:
                invocations.append(tuple(command))
                return ProcessResult(0, "")

            bad_specs = (
                MutationSpec("missing", source, "absent();", "x();"),
                MutationSpec("ambiguous", source, "dup();", "x();"),
                MutationSpec("missing-scope", source, "dup();", "x();", scope_start="void c()"),
                MutationSpec(
                    "missing-scope-end",
                    source,
                    "dup();",
                    "x();",
                    scope_start="void a()",
                    scope_end="void c()",
                ),
                MutationSpec(
                    "ambiguous-in-scope",
                    source,
                    "dup();",
                    "x();",
                    scope_start="void a()",
                ),
            )
            for spec in bad_specs:
                with self.subTest(spec=spec.name):
                    config = SuiteConfig(
                        root=root,
                        output_dir=root / f"out-{spec.name}",
                        target=target,
                        mutations=(spec,),
                    )
                    with self.assertRaises(RuntimeError):
                        run_suite(config, executor=fail_if_called)
                    self.assertEqual(invocations, [])
                    self.assertEqual(source.read_bytes(), original)

    def test_extract_receipt_exit_code_handles_unified_legacy_and_malformed(self):
        self.assertEqual(extract_receipt_exit_code({"cases": [{"case": "flow", "exit_code": 1}]}, "flow"), 1)
        self.assertEqual(extract_receipt_exit_code({"cases": [{"exit_code": 1}]}, "flow"), 1)
        self.assertEqual(extract_receipt_exit_code({"exit_code": 1}, "flow"), 1)
        self.assertIsNone(extract_receipt_exit_code({"cases": [{"case": "controls", "exit_code": 1}]}, "flow"))
        self.assertIsNone(extract_receipt_exit_code({"cases": []}, "flow"))
        self.assertIsNone(extract_receipt_exit_code({"exit_code": True}, "flow"))

    def test_production_catalog_configs_wire_expected_targets_and_outputs(self):
        runtime_config = check_mutations.build_config()
        self.assertIsInstance(runtime_config.target, RuntimeTestsExeTarget)
        self.assertEqual(runtime_config.output_dir, check_mutations.ROOT / ".quality" / "runtime-mutations")
        self.assertEqual(runtime_config.target.quarantine_paths, (runtime_config.target.exe,))
        self.assertIn("-target:Build", runtime_config.target.build_command)
        self.assertIn("-target:Rebuild", runtime_config.target.rebuild_command)
        self.assertEqual(len(runtime_config.mutations), 66)
        self.assertEqual(len(unique_cases(runtime_config.mutations)), 60)

        uav_config = check_typed_uav_mutations.build_config()
        self.assertIsInstance(uav_config.target, RuntimeTestsExeTarget)
        self.assertEqual(uav_config.output_dir, check_typed_uav_mutations.ROOT / ".quality" / "typed-uav-mutations")
        self.assertEqual(uav_config.target.quarantine_paths, (uav_config.target.exe,))
        self.assertEqual(len(uav_config.mutations), 14)
        self.assertEqual(len(unique_cases(uav_config.mutations)), 12)

        proxy_config = check_proxy_frame_mutations.build_config()
        self.assertIsInstance(proxy_config.target, ProxyFrameDllTarget)
        self.assertEqual(
            proxy_config.output_dir,
            check_proxy_frame_mutations.ROOT / ".quality" / "proxy-frame-mutations",
        )
        self.assertEqual(proxy_config.target.quarantine_paths, (proxy_config.target.dll,))
        self.assertEqual(proxy_config.target.dll.name, "d3d11.dll")
        self.assertIn("DirectX11/DirectX11.vcxproj", proxy_config.target.build_command)
        self.assertIn("-target:Build", proxy_config.target.build_command)
        self.assertIn("-target:Rebuild", proxy_config.target.rebuild_command)
        self.assertFalse(proxy_config.exist_ok)
        self.assertEqual(len(proxy_config.mutations), 10)
        self.assertEqual(
            unique_cases(proxy_config.mutations, proxy_config.extra_cases),
            ("flow", "controls", "flow1", "controls1"),
        )

    def test_relative_checkout_root_resolves_target_and_output_paths(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary).resolve()
            checkout = parent / "checkout"
            checkout.mkdir()
            previous_cwd = Path.cwd()
            try:
                import os

                os.chdir(parent)
                rel_root = Path("checkout")
                rt_config = check_mutations.build_config(rel_root)
                proxy_config = check_proxy_frame_mutations.build_config(rel_root)
                self.assertEqual(rt_config.root, checkout)
                self.assertTrue(rt_config.output_dir.is_absolute())
                self.assertTrue(rt_config.target.exe.is_absolute())
                self.assertEqual(proxy_config.root, checkout)
                self.assertTrue(proxy_config.target.dll.is_absolute())
                self.assertTrue(proxy_config.target.test_exe.is_absolute())
                self.assertTrue(proxy_config.target.fixture_dll.is_absolute())
            finally:
                os.chdir(previous_cwd)

    def test_failed_baseline_restores_or_quarantines_untrusted_binary(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve().resolve()
            src = root / "source.cpp"
            src.write_bytes(b"int ok = 1;\n")
            exe = root / "RuntimeTests.exe"
            exe.write_bytes(b"stale-mutant-binary")
            target = RuntimeTestsExeTarget.default(root, exe=exe)
            config = SuiteConfig(
                root=root,
                output_dir=root / "out",
                target=target,
                mutations=(MutationSpec("alpha", src, "int ok = 1;", "int ok = 0;"),),
            )
            calls: list[str] = []

            def fake_executor(command, log_path):
                del command
                calls.append(log_path.name)
                if log_path.name == "alpha-baseline.log":
                    return ProcessResult(1, "RUN alpha\nFAIL stale mutant\n")
                if log_path.name == "restored-build.log":
                    return ProcessResult(1, "rebuild failed")
                return ProcessResult(0, "")

            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                with self.assertRaisesRegex(RuntimeError, "Baseline must pass before mutation: alpha"):
                    run_suite(config, executor=fake_executor)

            self.assertEqual(calls, ["alpha-baseline.log", "restored-build.log"])
            self.assertFalse(exe.exists())
            self.assertIn("Production binary quarantined after cleanup failure", stderr.getvalue())

    def test_failed_quarantine_unlink_warns_instead_of_claiming_quarantine(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve().resolve()
            src = root / "source.cpp"
            src.write_bytes(b"int ok = 1;\n")
            # A non-empty directory at the artifact path causes Path.unlink to raise OSError/PermissionError.
            locked_artifact = root / "d3d11.dll"
            locked_artifact.mkdir()
            (locked_artifact / "held").write_bytes(b"locked")
            target = RuntimeTestsExeTarget.default(root, exe=locked_artifact)
            config = SuiteConfig(
                root=root,
                output_dir=root / "out",
                target=target,
                mutations=(MutationSpec("alpha", src, "int ok = 1;", "int ok = 0;"),),
            )

            def fake_executor(command, log_path):
                del command
                if log_path.name == "alpha-baseline.log":
                    return ProcessResult(1, "FAIL baseline")
                return ProcessResult(1, "rebuild failed")

            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                with self.assertRaisesRegex(RuntimeError, "Baseline must pass before mutation: alpha"):
                    run_suite(config, executor=fake_executor)

            err_text = stderr.getvalue()
            self.assertNotIn("Production binary quarantined after cleanup failure", err_text)
            self.assertIn("untrusted production artifacts could not be quarantined", err_text)
            self.assertIn(str(locked_artifact), err_text)


if __name__ == "__main__":
    unittest.main()
