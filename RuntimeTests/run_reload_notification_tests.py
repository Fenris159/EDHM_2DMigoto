"""Verify reload confirmation pixels, constants, warning independence and disk logging."""

import argparse

import product_dll_runner


def configuration(index, value, quiet, warnings):
    return product_dll_runner.compose_ini(
        logging={
            "debug": 0,
            "unbuffered": 1,
            "show_warnings": int(warnings),
            "show_reload_message": 0 if quiet else None,
        },
        extra_sections={"Constants": {"x": value, f"x{index}": 1}},
    )


def main(argv=None, *, process_runner=None):
    parser = argparse.ArgumentParser(description=__doc__)
    product_dll_runner.add_common_arguments(parser)
    parser.add_argument("--hardware", action="store_true")
    parser.add_argument(
        "--expect-visible",
        action="store_true",
        help="Old-DLL control: quiet cases must fail specifically on visible confirmation pixels",
    )
    args = parser.parse_args(argv)
    inputs = product_dll_runner.resolve_inputs({"dll": args.dll, "exe": args.exe})

    def evaluate(result, record):
        log = (result.directory / "d3d11_log.txt").read_text(encoding="utf-8", errors="replace")
        record["reload_log_count"] = log.count("> Reloaded config in")
        if args.expect_visible and result.case != "default":
            return (
                result.exit_code == 1
                and record["reload_log_count"] == 1
                and "suppressed reload notification remained visible" in result.stderr
            )
        return (
            result.exit_code == 0
            and record["reload_log_count"] == 1
            and f"PASS reload notification {result.case}" in result.stdout
        )

    cases = [
        product_dll_runner.CaseSpec(
            name=case,
            exe_name="ReloadNotificationTests.exe",
            args=[case] + (["hardware"] if args.hardware else []),
            files={
                "d3d11.dll": inputs["dll"],
                "ReloadNotificationTests.exe": inputs["exe"],
            },
            # The quiet setting first appears during reload; the new value and
            # extent must reach the GPU even when confirmation pixels disappear.
            text_files={
                "d3dx.ini": configuration(300, 1, False, False),
                "reload.ini": configuration(301, 7, case != "default", case == "warnings"),
            },
            evaluate=evaluate,
            format_output=lambda res, rec: f"{'PASS' if rec['passed'] else 'FAIL'} reload notification {res.case}\n",
        )
        for case in ("default", "quiet", "warnings")
    ]

    return product_dll_runner.run_suite(
        inputs=inputs,
        output_dir=args.output,
        cases=cases,
        runner=args.runner,
        metadata={"expected_visible_control": args.expect_visible},
        process_runner=process_runner,
    )


if __name__ == "__main__":
    main()
