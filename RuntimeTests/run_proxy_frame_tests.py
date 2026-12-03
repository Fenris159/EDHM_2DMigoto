"""Observe actual command output when a third-party DLL suppresses D3D11 Present."""

import argparse

import product_dll_runner


def configuration(case, *, constants):
    present = {"x": "x+1", "post y": "y+1"}
    extra_sections = {"Constants": constants, "Present": present}
    if case.startswith("controls"):
        present["preset"] = "PresetFrame"
        extra_sections["PresetFrame"] = {"w": 8, "transition": 1000}
        extra_sections["KeyFrame"] = {"key": "VK_F6", "type": "toggle", "z": 9}
    return product_dll_runner.compose_ini(
        logging={"unbuffered": 1, "show_warnings": 0},
        system={"config_initialization_delay": -1},
        hunting={"reload_config": "VK_F11"},
        extra_sections=extra_sections,
    )


def main(argv=None, *, process_runner=None):
    parser = argparse.ArgumentParser(description=__doc__)
    product_dll_runner.add_common_arguments(parser, include_fixture=True)
    parser.add_argument("--hardware", action="store_true")
    parser.add_argument("--expect-starvation", action="store_true")
    parser.add_argument("--case", choices=("flow", "controls", "flow1", "controls1"), default="flow")
    args = parser.parse_args(argv)
    inputs = product_dll_runner.resolve_inputs({"dll": args.dll, "exe": args.exe, "fixture": args.fixture})

    def evaluate(result, _record):
        if args.expect_starvation:
            return (
                result.exit_code == 1
                and "commands x=0 y=0 expected 1 1" in result.stdout
                and "Present commands were starved or duplicated" in result.stderr
            )
        return result.exit_code == 0 and "PASS proxy frame actions" in result.stdout

    spec = product_dll_runner.CaseSpec(
        name=args.case,
        exe_name="ProxyFrameTests.exe",
        args=[args.case] + (["hardware"] if args.hardware else []),
        files={
            "d3d11.dll": inputs["dll"],
            "ProxyFrameTests.exe": inputs["exe"],
            "FrameProxyFixture.dll": inputs["fixture"],
        },
        text_files={
            "d3dx.ini": configuration(args.case, constants={"x": 0, "y": 0, "z": 0, "w": 0}),
            "reload.ini": configuration(args.case, constants={"x": 10, "y": 20, "z": 30, "w": 40}),
        },
        evaluate=evaluate,
        format_output=lambda res, _rec: res.stdout,
        format_failure=lambda res, _rec: res.stderr or "proxy frame check failed",
    )

    return product_dll_runner.run_suite(
        inputs=inputs,
        output_dir=args.output,
        cases=[spec],
        runner=args.runner,
        metadata={"expected_starvation": args.expect_starvation},
        process_runner=process_runner,
    )


if __name__ == "__main__":
    main()
