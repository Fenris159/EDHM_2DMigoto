"""Exercise product_dll_runner and CLI runners through the injected process seam."""

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

import product_dll_runner
import run_proxy_chain_tests
import run_proxy_frame_tests
import run_reload_notification_tests


def write_pe_stub(path, machine=0x8664):
    image = bytearray(128)
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 60, 64)
    image[64:68] = b"PE\0\0"
    struct.pack_into("<H", image, 68, machine)
    path.write_bytes(image)


class ProductDllRunnerTests(unittest.TestCase):
    def test_normalize_runner_supports_none_string_and_sequences(self):
        self.assertEqual(product_dll_runner.normalize_runner(None), [])
        self.assertEqual(product_dll_runner.normalize_runner(""), [])
        self.assertEqual(product_dll_runner.normalize_runner("wine"), ["wine"])
        self.assertEqual(product_dll_runner.normalize_runner([""]), [])
        self.assertEqual(
            product_dll_runner.normalize_runner(["env", "WINEDEBUG=-all", "wine", ""]),
            ["env", "WINEDEBUG=-all", "wine"],
        )

    def test_compose_ini_merges_defaults_omits_none_and_appends_sections(self):
        ini = product_dll_runner.compose_ini(
            logging={"debug": 0, "show_reload_message": None},
            system={
                "load_library_redirect": 2,
                "allow_platform_update": None,
                "proxy_d3d11": "",
            },
            extra_sections={"Constants": {"x": 1}},
        )
        self.assertEqual(
            ini,
            "[Logging]\nenabled=1\ncalls=0\ndebug=0\n"
            "[System]\nload_library_redirect=2\nproxy_d3d11=\n"
            "[Hunting]\nhunting=0\n"
            "[Rendering]\nstereo_params=-1\nini_params=120\n"
            "[Constants]\nx=1\n",
        )

    def test_missing_input_fails_before_creating_output_directory(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            output = root / "evidence"
            with self.assertRaises(FileNotFoundError):
                product_dll_runner.run_suite(
                    inputs={"dll": root / "missing.dll"},
                    output_dir=output,
                    cases=[],
                    process_runner=lambda *args, **kwargs: self.fail("process should not run"),
                )
            self.assertFalse(output.exists())

    def test_existing_output_directory_is_rejected_without_overwriting_receipt(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "product.dll"
            dll.write_bytes(b"dll\n")
            output = root / "evidence"
            output.mkdir()
            sentinel = output / "results.json"
            sentinel.write_text('{"existing": true}\n', encoding="utf-8")
            with self.assertRaises(FileExistsError):
                product_dll_runner.run_suite(
                    inputs={"dll": dll},
                    output_dir=output,
                    cases=[],
                    process_runner=lambda *args, **kwargs: self.fail("process should not run"),
                )
            self.assertEqual(sentinel.read_text(encoding="utf-8"), '{"existing": true}\n')

    def test_duplicate_case_name_is_rejected_and_writes_receipt(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "product.dll"
            exe = root / "caller.exe"
            dll.write_bytes(b"dll\n")
            exe.write_bytes(b"exe\n")
            output = root / "evidence"

            def ok_runner(command, *, cwd, capture_output, timeout):
                return subprocess.CompletedProcess(command, 0, b"ok\n", b"")

            spec = product_dll_runner.CaseSpec(
                name="dup",
                exe_name="caller.exe",
                args=[],
                files={"d3d11.dll": dll, "caller.exe": exe},
                text_files={"d3dx.ini": product_dll_runner.compose_ini()},
                evaluate=lambda res, _rec: res.exit_code == 0,
            )
            with self.assertRaises(FileExistsError):
                product_dll_runner.run_suite(
                    inputs={"dll": dll, "exe": exe},
                    output_dir=output,
                    cases=[spec, spec],
                    process_runner=ok_runner,
                )
            receipt = json.loads((output / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(receipt["cases"], [{"case": "dup", "passed": True, "exit_code": 0}])

    def test_timeout_retains_partial_streams_and_original_error(self):
        for stdout, stderr, expected_out, expected_err in (
            (b"rendered\n\xff", b"GPU stalled\n", "rendered\n\ufffd", "GPU stalled\n"),
            ("initialized\n", None, "initialized\n", ""),
            (None, b"stderr\xfe\n", "", "stderr\ufffd\n"),
        ):
            with self.subTest(stdout=stdout, stderr=stderr), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                dll = root / "product.dll"
                exe = root / "caller.exe"
                dll.write_bytes(b"DLL fixture\n")
                exe.write_bytes(b"process fixture\n")
                output = root / "evidence"
                error = subprocess.TimeoutExpired("fixture", 60, output=stdout, stderr=stderr)

                def timeout_runner(command, *, cwd, capture_output, timeout):
                    self.assertTrue(capture_output)
                    self.assertEqual(timeout, 60)
                    raise error

                spec = product_dll_runner.CaseSpec(
                    name="timeout-case",
                    exe_name="caller.exe",
                    args=["arg1"],
                    files={"d3d11.dll": dll, "caller.exe": exe},
                    text_files={"d3dx.ini": product_dll_runner.compose_ini()},
                    evaluate=lambda _res, _rec: True,
                )
                with self.assertRaises(subprocess.TimeoutExpired) as raised:
                    product_dll_runner.run_suite(
                        inputs={"dll": dll, "exe": exe},
                        output_dir=output,
                        cases=[spec],
                        runner="wine",
                        metadata={"suite": "unit"},
                        process_runner=timeout_runner,
                    )
                self.assertIs(raised.exception, error)
                case_dir = output / "timeout-case"
                self.assertEqual((case_dir / "stdout.txt").read_text(encoding="utf-8"), expected_out)
                self.assertEqual((case_dir / "stderr.txt").read_text(encoding="utf-8"), expected_err)
                receipt = json.loads((output / "results.json").read_text(encoding="utf-8"))
                self.assertEqual(receipt["suite"], "unit")
                self.assertEqual(
                    receipt["inputs"]["dll"]["sha256"],
                    hashlib.sha256(b"DLL fixture\n").hexdigest(),
                )
                self.assertEqual(
                    receipt["cases"],
                    [{"case": "timeout-case", "passed": False, "timeout": True}],
                )

    def test_fail_fast_false_collects_all_cases_before_raising(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "product.dll"
            exe = root / "caller.exe"
            dll.write_bytes(b"dll\n")
            exe.write_bytes(b"exe\n")
            output = root / "evidence"
            seen = []

            def fake_runner(command, *, cwd, capture_output, timeout):
                case_name = command[-1]
                seen.append((case_name, cwd.name))
                code = 1 if case_name == "first" else 0
                return subprocess.CompletedProcess(command, code, b"out\n", b"err\n")

            cases = [
                product_dll_runner.CaseSpec(
                    name=name,
                    exe_name="caller.exe",
                    args=[name],
                    files={"d3d11.dll": dll, "caller.exe": exe},
                    text_files={"d3dx.ini": product_dll_runner.compose_ini()},
                    evaluate=lambda res, _rec: res.exit_code == 0,
                )
                for name in ("first", "second")
            ]
            with self.assertRaisesRegex(RuntimeError, "custom failure summary"):
                product_dll_runner.run_suite(
                    inputs={"dll": dll, "exe": exe},
                    output_dir=output,
                    cases=cases,
                    fail_fast=False,
                    failure_message="custom failure summary",
                    process_runner=fake_runner,
                )
            self.assertEqual(seen, [("first", "first"), ("second", "second")])
            receipt = json.loads((output / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(
                receipt["cases"],
                [
                    {"case": "first", "passed": False, "exit_code": 1},
                    {"case": "second", "passed": True, "exit_code": 0},
                ],
            )

    def test_default_process_tree_seam_runs_real_subprocess(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "product.dll"
            script = root / "probe.py"
            dll.write_bytes(b"dll\n")
            script.write_text(
                "import pathlib, sys\n"
                "assert pathlib.Path('d3dx.ini').is_file()\n"
                "print('PASS', sys.argv[1])\n",
                encoding="utf-8",
            )
            output = root / "evidence"
            spec = product_dll_runner.CaseSpec(
                name="real-process",
                exe_name="probe.py",
                args=["ok"],
                files={"d3d11.dll": dll, "probe.py": script},
                text_files={"d3dx.ini": product_dll_runner.compose_ini()},
                evaluate=lambda res, _rec: res.exit_code == 0 and "PASS ok" in res.stdout,
            )
            receipt = product_dll_runner.run_suite(
                inputs={"dll": dll, "exe": script},
                output_dir=output,
                cases=[spec],
                runner=[sys.executable],
            )
            self.assertEqual(receipt["cases"], [{"case": "real-process", "passed": True, "exit_code": 0}])
            self.assertEqual((output / "real-process" / "stdout.txt").read_text(encoding="utf-8"), "PASS ok\n")

    def test_decode_stream_normalizes_crlf_without_doubling_newlines(self):
        self.assertEqual(product_dll_runner.decode_stream(b"PASS ok\r\nline2\r"), "PASS ok\nline2\n")
        self.assertEqual(product_dll_runner.decode_stream("PASS ok\r\n"), "PASS ok\n")


class ReloadRunnerCliTests(unittest.TestCase):
    def test_timeout_retains_partial_streams_and_original_error(self):
        for stdout, stderr, expected_out, expected_err in (
            (b"rendered\n\xff", b"GPU stalled\n", "rendered\n\ufffd", "GPU stalled\n"),
            ("initialized\n", None, "initialized\n", ""),
        ):
            with self.subTest(stdout=stdout), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                dll = root / "product.dll"
                exe = root / "caller.exe"
                dll.write_bytes(b"DLL fixture\n")
                exe.write_bytes(b"process fixture\n")
                output = root / "evidence"
                error = subprocess.TimeoutExpired("fixture", 60, output=stdout, stderr=stderr)

                def timeout_runner(command, *, cwd, capture_output, timeout):
                    raise error

                argv = ["--dll", str(dll), "--exe", str(exe), "--output", str(output)]
                with self.assertRaises(subprocess.TimeoutExpired) as raised:
                    run_reload_notification_tests.main(argv, process_runner=timeout_runner)
                self.assertIs(raised.exception, error)
                case = output / "default"
                self.assertEqual(sorted(p.name for p in case.glob("*.txt")), ["stderr.txt", "stdout.txt"])
                self.assertEqual((case / "stdout.txt").read_text(encoding="utf-8"), expected_out)
                self.assertEqual((case / "stderr.txt").read_text(encoding="utf-8"), expected_err)
                self.assertEqual(
                    json.loads((output / "results.json").read_text(encoding="utf-8"))["cases"],
                    [{"case": "default", "passed": False, "timeout": True}],
                )

    def test_reload_runner_passes_all_three_cases_and_stages_ini(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "product.dll"
            exe = root / "ReloadNotificationTests.exe"
            dll.write_bytes(b"dll\n")
            exe.write_bytes(b"exe\n")
            output = root / "evidence"
            commands = []

            def fake_runner(command, *, cwd, capture_output, timeout):
                commands.append(command)
                case = cwd.name
                (cwd / "d3d11_log.txt").write_text("> Reloaded config in 1 ms\n", encoding="utf-8")
                return subprocess.CompletedProcess(command, 0, f"PASS reload notification {case}\n".encode(), b"")

            argv = [
                "--dll", str(dll),
                "--exe", str(exe),
                "--output", str(output),
                "--runner", "env", "WINEDEBUG=-all", "wine",
                "--hardware",
            ]
            receipt = run_reload_notification_tests.main(argv, process_runner=fake_runner)
            self.assertFalse(receipt["expected_visible_control"])
            self.assertEqual([c["case"] for c in receipt["cases"]], ["default", "quiet", "warnings"])
            self.assertTrue(all(c["passed"] and c["reload_log_count"] == 1 for c in receipt["cases"]))
            for command, case in zip(commands, ("default", "quiet", "warnings")):
                self.assertEqual(command[:3], ["env", "WINEDEBUG=-all", "wine"])
                self.assertEqual(command[-2:], [case, "hardware"])
            self.assertNotIn("show_reload_message=0", (output / "default" / "reload.ini").read_text(encoding="utf-8"))
            self.assertIn("show_reload_message=0", (output / "quiet" / "reload.ini").read_text(encoding="utf-8"))
            self.assertIn("show_warnings=1", (output / "warnings" / "reload.ini").read_text(encoding="utf-8"))

    def test_reload_runner_expect_visible_control(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "old.dll"
            exe = root / "ReloadNotificationTests.exe"
            dll.write_bytes(b"old\n")
            exe.write_bytes(b"exe\n")
            output = root / "baseline"

            def old_dll_runner(command, *, cwd, capture_output, timeout):
                case = cwd.name
                (cwd / "d3d11_log.txt").write_text("> Reloaded config in 1 ms\n", encoding="utf-8")
                if case == "default":
                    return subprocess.CompletedProcess(command, 0, b"PASS reload notification default\n", b"")
                return subprocess.CompletedProcess(
                    command, 1, b"", b"FAIL: suppressed reload notification remained visible\n"
                )

            argv = ["--dll", str(dll), "--exe", str(exe), "--output", str(output), "--expect-visible"]
            receipt = run_reload_notification_tests.main(argv, process_runner=old_dll_runner)
            self.assertTrue(receipt["expected_visible_control"])
            self.assertEqual([c["exit_code"] for c in receipt["cases"]], [0, 1, 1])
            self.assertTrue(all(c["passed"] for c in receipt["cases"]))


class ProxyFrameRunnerCliTests(unittest.TestCase):
    def test_proxy_frame_runner_emits_unified_schema_and_controls_ini(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "product.dll"
            exe = root / "ProxyFrameTests.exe"
            fixture = root / "FrameProxyFixture.dll"
            for path, content in ((dll, b"dll\n"), (exe, b"exe\n"), (fixture, b"fixture\n")):
                path.write_bytes(content)
            output = root / "controls-results"
            captured = []

            def fake_runner(command, *, cwd, capture_output, timeout):
                captured.append((command, cwd))
                return subprocess.CompletedProcess(command, 0, b"PASS proxy frame actions\n", b"")

            argv = [
                "--dll", str(dll),
                "--exe", str(exe),
                "--fixture", str(fixture),
                "--case", "controls",
                "--output", str(output),
                "--runner", "wine",
                "--hardware",
            ]
            receipt = run_proxy_frame_tests.main(argv, process_runner=fake_runner)
            saved = json.loads((output / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(receipt, saved)
            self.assertEqual(set(saved["inputs"].keys()), {"dll", "exe", "fixture"})
            self.assertFalse(saved["expected_starvation"])
            self.assertEqual(saved["cases"], [{"case": "controls", "passed": True, "exit_code": 0}])
            self.assertEqual(captured[0][0][0], "wine")
            self.assertEqual(captured[0][0][-2:], ["controls", "hardware"])
            ini = (output / "controls" / "d3dx.ini").read_text(encoding="utf-8")
            self.assertIn("[PresetFrame]", ini)
            self.assertIn("[KeyFrame]", ini)
            reload_ini = (output / "controls" / "reload.ini").read_text(encoding="utf-8")
            self.assertIn("x=10\ny=20\nz=30\nw=40\n", reload_ini)

    def test_proxy_frame_expect_starvation_and_timeout_receipt(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "old.dll"
            exe = root / "ProxyFrameTests.exe"
            fixture = root / "FrameProxyFixture.dll"
            for path in (dll, exe, fixture):
                path.write_bytes(b"stub\n")

            starved_output = root / "starved"

            def starved_runner(command, *, cwd, capture_output, timeout):
                return subprocess.CompletedProcess(
                    command,
                    1,
                    b"commands x=0 y=0 expected 1 1\n",
                    b"FAIL: Present commands were starved or duplicated\n",
                )

            argv = [
                "--dll", str(dll),
                "--exe", str(exe),
                "--fixture", str(fixture),
                "--output", str(starved_output),
                "--expect-starvation",
            ]
            receipt = run_proxy_frame_tests.main(argv, process_runner=starved_runner)
            self.assertTrue(receipt["expected_starvation"])
            self.assertEqual(receipt["cases"], [{"case": "flow", "passed": True, "exit_code": 1}])

            timeout_output = root / "timed-out"
            timeout_error = subprocess.TimeoutExpired("frame", 60, output=b"partial\xff", stderr=None)

            def timeout_runner(command, *, cwd, capture_output, timeout):
                raise timeout_error

            with self.assertRaises(subprocess.TimeoutExpired) as raised:
                run_proxy_frame_tests.main(
                    [
                        "--dll", str(dll),
                        "--exe", str(exe),
                        "--fixture", str(fixture),
                        "--output", str(timeout_output),
                    ],
                    process_runner=timeout_runner,
                )
            self.assertIs(raised.exception, timeout_error)
            self.assertEqual((timeout_output / "flow" / "stdout.txt").read_text(encoding="utf-8"), "partial\ufffd")
            self.assertEqual((timeout_output / "flow" / "stderr.txt").read_text(encoding="utf-8"), "")
            saved = json.loads((timeout_output / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(saved["cases"], [{"case": "flow", "passed": False, "timeout": True}])


class ProxyChainRunnerCliTests(unittest.TestCase):
    def test_d3d12_only_collects_all_cases_and_accepts_runner_forms(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "d3d11.dll"
            fixture = root / "ProxyChainFixture.dll"
            exe = root / "ProxyChainTests.exe"
            dll.write_bytes(b"dll\n")
            fixture.write_bytes(b"fixture\n")
            write_pe_stub(exe, 0x8664)
            output = root / "d3d12-results"
            commands = []

            def fake_runner(command, *, cwd, capture_output, timeout):
                commands.append(command)
                case = cwd.name
                if case == "d3d12-legacy":
                    (cwd / "d3d11_log.txt").write_text("FATAL: Unsupported DirectX Version!\n", encoding="utf-8")
                else:
                    (cwd / "d3d11_log.txt").write_text("ok\n", encoding="utf-8")
                stdout = "".join(f"PASS {case} creation {i}\n" for i in range(1, 5)).encode()
                return subprocess.CompletedProcess(command, 0, stdout, b"")

            argv = [
                "--d3d12-only",
                "--dll", str(dll),
                "--fixture", str(fixture),
                "--exe", str(exe),
                "--output", str(output),
                "--runner", "",
            ]
            with self.assertRaisesRegex(RuntimeError, "D3D12 helper swap-chain checks failed"):
                run_proxy_chain_tests.main(argv, process_runner=fake_runner)

            self.assertEqual(len(commands), 4)
            self.assertTrue(all(cmd[0].endswith("ProxyChainTests.exe") for cmd in commands))
            receipt = json.loads((output / "results.json").read_text(encoding="utf-8"))
            self.assertEqual(receipt["target_machine"], 0x8664)
            self.assertEqual(
                [(c["case"], c["passed"], c["no_false_dx12_warning"]) for c in receipt["cases"]],
                [
                    ("d3d12-hwnd", True, True),
                    ("d3d12-legacy", False, False),
                    ("d3d12-composition", True, True),
                    ("d3d12-corewindow", True, True),
                ],
            )

    def test_shutdown_only_expect_failure_and_runner_prefix(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            dll = root / "old.dll"
            fixture = root / "ProxyChainFixture.dll"
            exe = root / "ProxyChainTests.exe"
            dll.write_bytes(b"old\n")
            fixture.write_bytes(b"fixture\n")
            write_pe_stub(exe, 0x014C)
            output = root / "shutdown-control"
            commands = []

            def fake_runner(command, *, cwd, capture_output, timeout):
                commands.append(command)
                case = cwd.name
                if "shutdown" in case:
                    (cwd / "shutdown-complete.txt").write_bytes(b"")
                    return subprocess.CompletedProcess(command, 0, f"PASS {case} creation 1\n".encode(), b"")
                stdout = "".join(f"PASS {case} creation {i}\n" for i in range(1, 5)).encode()
                return subprocess.CompletedProcess(command, 0, stdout, b"")

            argv = [
                "--shutdown-only",
                "--expect-shutdown-failure",
                "--dll", str(dll),
                "--fixture", str(fixture),
                "--exe", str(exe),
                "--output", str(output),
                "--runner", "wine",
            ]
            receipt = run_proxy_chain_tests.main(argv, process_runner=fake_runner)
            self.assertEqual(receipt["target_machine"], 0x014C)
            self.assertTrue(all(cmd[0] == "wine" for cmd in commands))
            self.assertEqual(
                [c["case"] for c in receipt["cases"]],
                ["standalone-shutdown", "chain-shutdown", "standalone-unload"],
            )
            self.assertTrue(all(c["passed"] for c in receipt["cases"]))
            for case_record in receipt["cases"][:2]:
                self.assertEqual(case_record["completion_bytes"], "")
                self.assertFalse(case_record["retained_release_completed"])


if __name__ == "__main__":
    unittest.main()
