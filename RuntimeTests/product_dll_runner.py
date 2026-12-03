"""Shared staging, execution, timeout retention, and receipt writer for product-DLL tests."""

from __future__ import annotations

from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

import process_tree


DEFAULT_LOGGING = (
    ("enabled", 1),
    ("calls", 0),
)
DEFAULT_SYSTEM = (
    ("load_library_redirect", 0),
    ("allow_platform_update", 1),
)
DEFAULT_HUNTING = (
    ("hunting", 0),
)
DEFAULT_RENDERING = (
    ("stereo_params", -1),
    ("ini_params", 120),
)


def sha256_file(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def resolve_inputs(raw_inputs):
    return {name: Path(path).resolve(strict=True) for name, path in raw_inputs.items()}


def input_receipts(inputs):
    return {
        name: {"path": str(path), "sha256": sha256_file(path)}
        for name, path in inputs.items()
    }


def normalize_runner(runner):
    if runner is None:
        return []
    if isinstance(runner, str):
        return [runner] if runner else []
    return [str(part) for part in runner if part]


def decode_stream(captured):
    if isinstance(captured, bytes):
        text = captured.decode("utf-8", errors="replace")
    else:
        text = captured or ""
    return text.replace("\r\n", "\n").replace("\r", "\n")


def _render_section(name, entries):
    lines = [f"[{name}]"]
    if isinstance(entries, Mapping):
        for key, value in entries.items():
            if value is not None:
                lines.append(f"{key}={value}")
    else:
        for entry in entries:
            if entry is not None:
                lines.append(str(entry))
    return "\n".join(lines) + "\n"


def _merge_defaults(defaults, overrides):
    merged = dict(defaults)
    if overrides:
        for key, value in overrides.items():
            if value is None:
                merged.pop(key, None)
            else:
                merged[key] = value
    return merged


def compose_ini(*, logging=None, system=None, hunting=None, rendering=None, extra_sections=None):
    sections = [
        ("Logging", _merge_defaults(DEFAULT_LOGGING, logging)),
        ("System", _merge_defaults(DEFAULT_SYSTEM, system)),
        ("Hunting", _merge_defaults(DEFAULT_HUNTING, hunting)),
        ("Rendering", _merge_defaults(DEFAULT_RENDERING, rendering)),
    ]
    if extra_sections:
        items = extra_sections.items() if isinstance(extra_sections, Mapping) else extra_sections
        for name, entries in items:
            if entries:
                sections.append((name, entries))
    return "".join(_render_section(name, entries) for name, entries in sections)


def add_common_arguments(parser, *, include_fixture=False):
    parser.add_argument("--dll", required=True, type=Path)
    if include_fixture:
        parser.add_argument("--fixture", required=True, type=Path)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--runner", nargs="*", default=[])


@dataclass(frozen=True)
class CaseResult:
    case: str
    directory: Path
    exit_code: int
    stdout: str
    stderr: str


@dataclass(frozen=True)
class CaseSpec:
    name: str
    exe_name: str
    args: Sequence[str]
    files: Mapping[str, Path]
    text_files: Mapping[str, str]
    evaluate: Callable[[CaseResult, dict], bool]
    timeout: float = 60
    format_output: Callable[[CaseResult, dict], str] | None = None
    format_failure: Callable[[CaseResult, dict], str] | None = None


def run_suite(
    *,
    inputs,
    output_dir,
    cases,
    runner=None,
    metadata=None,
    fail_fast=True,
    failure_message=None,
    process_runner=None,
):
    resolved_inputs = resolve_inputs(inputs)
    receipts = input_receipts(resolved_inputs)
    runner_prefix = normalize_runner(runner)
    execute = process_tree.run if process_runner is None else process_runner

    output = Path(output_dir).resolve()
    output.mkdir(parents=True, exist_ok=False)

    records = []
    evidence = {"inputs": receipts}
    if metadata:
        evidence.update(metadata)
    evidence["cases"] = records

    try:
        for spec in cases:
            directory = output / spec.name
            directory.mkdir(exist_ok=False)
            for dest_name, source_path in spec.files.items():
                shutil.copy2(source_path, directory / dest_name)
            for dest_name, content in spec.text_files.items():
                (directory / dest_name).write_text(content, encoding="utf-8")

            command = runner_prefix + [str(directory / spec.exe_name), *(str(arg) for arg in spec.args)]
            record = {"case": spec.name, "passed": False}
            records.append(record)

            try:
                completed = execute(command, cwd=directory, capture_output=True, timeout=spec.timeout)
            except subprocess.TimeoutExpired as error:
                record["timeout"] = True
                (directory / "stdout.txt").write_text(decode_stream(error.stdout), encoding="utf-8")
                (directory / "stderr.txt").write_text(decode_stream(error.stderr), encoding="utf-8")
                raise

            stdout = decode_stream(completed.stdout)
            stderr = decode_stream(completed.stderr)
            (directory / "stdout.txt").write_text(stdout, encoding="utf-8")
            (directory / "stderr.txt").write_text(stderr, encoding="utf-8")
            record["exit_code"] = completed.returncode

            result = CaseResult(
                case=spec.name,
                directory=directory,
                exit_code=completed.returncode,
                stdout=stdout,
                stderr=stderr,
            )
            record["passed"] = bool(spec.evaluate(result, record))

            if spec.format_output is not None:
                rendered = spec.format_output(result, record)
                if rendered:
                    print(rendered, end="", flush=True)
            else:
                status = "PASS" if record["passed"] else "FAIL"
                print(f"{status} {spec.name}: exit {completed.returncode}", flush=True)

            if not record["passed"] and fail_fast:
                message = (
                    spec.format_failure(result, record)
                    if spec.format_failure is not None
                    else f"{spec.name}: {stdout}\n{stderr}"
                )
                raise RuntimeError(message)

        if not fail_fast and any(not record["passed"] for record in records):
            raise RuntimeError(failure_message or "Product DLL checks failed; see per-case evidence")
    finally:
        (output / "results.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")

    return evidence
