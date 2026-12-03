"""Exercise the built product DLL across a third-party D3D11 proxy boundary."""

import argparse
import os
from pathlib import Path
import struct

import product_dll_runner


EDUP_SETTINGS = (
    "[advanced]\nreal_dll=d3d11_edhm.dll\nd3d11_fixes=1\n"
    "[fix]\ntemporal_aa=off\n[d3d11]\nfocus_on_launch=0\n[hotkey]\nmenu=F8\n"
)


def pe_machine(path):
    data = path.read_bytes()
    if len(data) < 64 or data[:2] != b"MZ":
        raise ValueError(f"Not a PE file: {path}")
    header = struct.unpack_from("<I", data, 60)[0]
    if header + 6 > len(data) or data[header:header + 4] != b"PE\0\0":
        raise ValueError(f"Invalid PE header: {path}")
    return struct.unpack_from("<H", data, header + 4)[0]


def matching_version_library(system_root, target_machine):
    for folder in ("system32", "syswow64", "sysnative"):
        candidate = system_root / folder / "version.dll"
        if candidate.is_file() and pe_machine(candidate) == target_machine:
            return candidate
    raise RuntimeError(f"No loadable version.dll for PE machine 0x{target_machine:04x}")


def select_cases(args):
    if args.shutdown_only:
        cases = ["standalone-shutdown", "chain-shutdown", "standalone-unload"]
        if args.edup:
            cases += ["edup-shutdown"]
        return cases
    if args.d3d12_only:
        return ["d3d12-hwnd", "d3d12-legacy", "d3d12-composition", "d3d12-corewindow"]

    mixed_cases = ["chain-downstream-lazy", "chain-downstream-early", "chain-downstream-swap-early"]
    control = args.expect_bypass or args.expect_downstream_bypass
    cases = mixed_cases if args.expect_downstream_bypass else ["chain-lazy", "chain-early", "chain-swap-early"] + mixed_cases
    if not control:
        cases += [
            "standalone",
            "downstream",
            "missing-proxy",
            "self-proxy",
            "invalid-proxy",
            "feature-level-default",
            "feature-level-force",
            "feature-level-lazy",
            "feature-level-hooked",
            "chain-feature-level",
        ]
    if args.edup:
        cases += ["edup"]
    return cases


def build_ini(case, proxy):
    # Omit allow_platform_update in feature-level cases to verify its modern default,
    # and keep load_library_redirect=2 with wine_compat=0 in chain-feature-level so
    # the system-load assertion exercises the renamed-DLL rule even under Wine.
    system = {
        "load_library_redirect": 2 if case == "chain-feature-level" else 0,
        "wine_compat": 0 if case == "chain-feature-level" else None,
        "allow_platform_update": None if "feature-level" in case else 1,
        "allow_create_device": 2 if case == "feature-level-force" else None,
        "hook": "recommended" if case == "feature-level-hooked" else None,
        "proxy_d3d11": proxy,
    }
    extra_sections = {}
    if case.startswith("d3d12-"):
        extra_sections["Device"] = {"width": 640, "height": 480}
    if "feature-level" in case:
        extra_sections["Constants"] = {"x": 1}
    return product_dll_runner.compose_ini(
        logging={"debug": 0},
        system=system,
        extra_sections=extra_sections,
    )


def evaluate_case(result, record, *, args, target_machine):
    case = result.case
    directory = result.directory
    expected_creations = (
        0 if case == "feature-level-lazy"
        else 1 if case.startswith("edup") or "shutdown" in case
        else 2 if "feature-level" in case
        else 4
    )
    completed_creations = sum(line.startswith(f"PASS {case} creation ") for line in result.stdout.splitlines())
    record["completed_creations"] = completed_creations

    if case.startswith("edup"):
        logs = "\n".join(
            path.read_text(encoding="utf-8", errors="replace")
            for path in (directory / "edvr_logs").glob("*gfx*.log")
        )
        # EDUP's published startup/frame-boundary diagnostics expose whether
        # the actual outer DLL is active, beyond merely loading successfully.
        record["edup_chain_selected"] = "chaining through " in logs and "d3d11_edhm.dll" in logs
        record["edup_device_attached"] = "D3D11 device " in logs
        record["edup_present_active"] = "Present is running on thread " in logs
        wanted = not args.expect_bypass
        passed = (
            result.exit_code == 0
            and completed_creations == expected_creations
            and record["edup_chain_selected"]
            and record["edup_device_attached"] == wanted
            and record["edup_present_active"] == wanted
        )
    elif args.expect_downstream_bypass:
        # The outer BGRA policy must survive while only the child
        # single-threaded policy disappears. An outer bypass is a
        # different regression and must not satisfy this control.
        record["outer_only_device_policy"] = (
            "Device policy: wanted 0x21, received 0x20" in result.stderr.splitlines()
        )
        passed = (
            result.exit_code == 1
            and record["outer_only_device_policy"]
            and "proxy device policy was bypassed" in result.stderr
        )
    elif args.expect_bypass:
        passed = result.exit_code == 1 and (
            "proxy device policy was bypassed" in result.stderr
            or "proxy swap-chain policy was bypassed" in result.stderr
        )
    else:
        creations_ok = result.exit_code == 0 and completed_creations == expected_creations
        if case == "invalid-proxy":
            log = (directory / "d3d11_log.txt").read_text(encoding="utf-8", errors="replace")
            record["invalid_proxy_machine"] = pe_machine(directory / "invalid.dll")
            record["missing_exports_rejected"] = "Rejected chained d3d11: required exports are missing" in log
            passed = (
                creations_ok
                and record["invalid_proxy_machine"] == target_machine
                and record["missing_exports_rejected"]
            )
        elif case == "feature-level-lazy":
            lines = result.stdout.splitlines()
            record["lazy_context1_checked"] = f"PASS {case} lazy context1" in lines
            passed = creations_ok and record["lazy_context1_checked"]
        elif "feature-level" in case:
            lines = result.stdout.splitlines()
            record["modern_interfaces_checked"] = f"PASS {case} modern interfaces" in lines
            record["downlevel_policy_checked"] = f"PASS {case} downlevel policy" in lines
            if case == "feature-level-hooked":
                record["lazy_context1_checked"] = f"PASS {case} lazy context1" in lines
                passed = (
                    creations_ok
                    and record["lazy_context1_checked"]
                    and record["modern_interfaces_checked"]
                    and record["downlevel_policy_checked"]
                )
            else:
                passed = (
                    creations_ok
                    and record["modern_interfaces_checked"]
                    and record["downlevel_policy_checked"]
                )
        else:
            passed = creations_ok

    if case.startswith("d3d12-"):
        try:
            log = (directory / "d3d11_log.txt").read_text(encoding="utf-8", errors="replace")
        except OSError as error:
            record["log_read_error"] = f"{type(error).__name__}: {error}"
            record["no_false_dx12_warning"] = False
        else:
            record["no_false_dx12_warning"] = (
                "FATAL: Unsupported DirectX Version!" not in log
                and "3DMigoto does not support DirectX 12" not in log
            )
        passed = passed and record["no_false_dx12_warning"]

    if "shutdown" in case:
        completion = directory / "shutdown-complete.txt"
        record["completion_bytes"] = completion.read_bytes().hex() if completion.is_file() else None
        record["retained_release_completed"] = completion.is_file() and completion.read_bytes() == b"released\n"
        passed = passed and record["retained_release_completed"]
        if args.expect_shutdown_failure:
            # Creation and the opened receipt prove setup succeeded.
            # Windows can suppress an exception during process teardown,
            # so an exit code alone is insufficient for this control.
            setup_ok = completed_creations == 1
            if case.startswith("edup"):
                setup_ok = (
                    setup_ok
                    and record["edup_chain_selected"]
                    and record["edup_device_attached"]
                    and record["edup_present_active"]
                )
            passed = setup_ok and completion.is_file() and completion.read_bytes() == b""

    return passed


def build_case_spec(case, *, inputs, edup, args, target_machine):
    files = {"ProxyChainTests.exe": inputs["exe"]}
    chain = case.startswith("chain-") or case.startswith("edup")
    files["d3d11_edhm.dll" if chain else "d3d11.dll"] = inputs["dll"]
    if chain:
        files["d3d11.dll"] = edup if case.startswith("edup") else inputs["fixture"]
    if "shutdown" in case:
        files["ResourceRetainer.dll"] = inputs["fixture"]

    proxy = ""
    if "downstream" in case:
        files["downstream.dll"] = inputs["fixture"]
        proxy = "downstream.dll"
    elif case == "missing-proxy":
        proxy = "missing.dll"
    elif case == "self-proxy":
        proxy = "d3d11.dll"
    elif case == "invalid-proxy":
        # A real Windows library without the two required D3D11 exports.
        system = matching_version_library(args.system_root or Path(os.environ["SystemRoot"]), target_machine)
        files["invalid.dll"] = system
        proxy = "invalid.dll"

    text_files = {"d3dx.ini": build_ini(case, proxy)}
    if case.startswith("edup"):
        text_files["edvr.ini"] = EDUP_SETTINGS
        text_files["edvr-flat.ini"] = EDUP_SETTINGS

    return product_dll_runner.CaseSpec(
        name=case,
        exe_name="ProxyChainTests.exe",
        args=[case],
        files=files,
        text_files=text_files,
        evaluate=lambda result, record: evaluate_case(result, record, args=args, target_machine=target_machine),
    )


def main(argv=None, *, process_runner=None):
    parser = argparse.ArgumentParser(description=__doc__)
    product_dll_runner.add_common_arguments(parser, include_fixture=True)
    parser.add_argument("--system-root", type=Path)
    parser.add_argument("--edup", type=Path)
    controls = parser.add_mutually_exclusive_group()
    controls.add_argument("--expect-bypass", action="store_true")
    controls.add_argument("--expect-downstream-bypass", action="store_true")
    controls.add_argument("--shutdown-only", action="store_true")
    controls.add_argument("--d3d12-only", action="store_true")
    parser.add_argument("--expect-shutdown-failure", action="store_true")
    args = parser.parse_args(argv)
    if args.expect_shutdown_failure and not args.shutdown_only:
        parser.error("--expect-shutdown-failure requires --shutdown-only")

    inputs = product_dll_runner.resolve_inputs({"dll": args.dll, "fixture": args.fixture, "exe": args.exe})
    edup = args.edup.resolve(strict=True) if args.edup else None
    target_machine = pe_machine(inputs["exe"])
    case_names = select_cases(args)
    cases = [
        build_case_spec(case, inputs=inputs, edup=edup, args=args, target_machine=target_machine)
        for case in case_names
    ]
    metadata = {
        "expected_bypass": args.expect_bypass,
        "shutdown_only": args.shutdown_only,
        "d3d12_only": args.d3d12_only,
        "expected_shutdown_failure": args.expect_shutdown_failure,
        "expected_downstream_bypass": args.expect_downstream_bypass,
        "target_machine": target_machine,
        "edup_sha256": product_dll_runner.sha256_file(edup) if edup else None,
    }
    return product_dll_runner.run_suite(
        inputs=inputs,
        output_dir=args.output,
        cases=cases,
        runner=args.runner,
        metadata=metadata,
        fail_fast=not args.d3d12_only,
        failure_message="D3D12 helper swap-chain checks failed; see per-case evidence",
        process_runner=process_runner,
    )


if __name__ == "__main__":
    main()
