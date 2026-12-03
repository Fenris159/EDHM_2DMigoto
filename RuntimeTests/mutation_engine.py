"""Parameterized mutation-testing engine with source restoration and artifact quarantine."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from typing import Any, Callable, Optional, Protocol, Sequence, Union

from process_tree import run as run_process


def native_case(mutation_name: str) -> str:
    """Return the native test case name for a mutation label."""
    return mutation_name.split("--", 1)[0]


def msbuild_command(
    root: Path,
    project: str,
    *,
    configuration: str = "Release",
    platform: str = "x64",
    target: str = "Build",
    strict_build: bool = True,
) -> tuple[str, ...]:
    """Build the standard MSBuild invocation for a native project."""
    return (
        "msbuild",
        project,
        f"-property:Configuration={configuration}",
        f"-property:Platform={platform}",
        f"-property:SolutionDir={root}/",
        f"-property:EdhmStrictBuild={'true' if strict_build else 'false'}",
        f"-target:{target}",
        "-nodeReuse:false",
        "-verbosity:minimal",
        "-restore:false",
    )


def _as_bytes(data: Union[bytes, bytearray, str, None]) -> bytes:
    if data is None:
        return b""
    if isinstance(data, str):
        return data.encode("utf-8", errors="replace")
    return bytes(data)


def extract_receipt_exit_code(
    receipt: dict[str, Any],
    case: Optional[str] = None,
) -> Optional[int]:
    """Extract exit_code from unified {"cases": [...]} or legacy flat receipts."""
    if "cases" in receipt:
        cases = receipt["cases"]
        if not isinstance(cases, list) or not cases:
            return None
        entry: Optional[dict[str, Any]] = None
        if case is not None:
            for candidate in cases:
                if isinstance(candidate, dict) and candidate.get("case") == case:
                    entry = candidate
                    break
        if entry is None:
            first = cases[0]
            if isinstance(first, dict) and (case is None or "case" not in first):
                entry = first
        if not isinstance(entry, dict):
            return None
        value = entry.get("exit_code")
        return value if isinstance(value, int) and not isinstance(value, bool) else None
    value = receipt.get("exit_code")
    return value if isinstance(value, int) and not isinstance(value, bool) else None


@dataclass(frozen=True)
class MutationSpec:
    """Declarative single-location source mutation, optionally scoped to a region."""

    name: str
    path: Path
    old: str
    new: str
    scope_start: Optional[str] = None
    scope_end: Optional[str] = None
    case: Optional[str] = None

    def __post_init__(self) -> None:
        object.__setattr__(self, "path", Path(self.path))
        if not self.name:
            raise ValueError("Mutation name must not be empty")
        if not self.old:
            raise ValueError(f"Mutation match text must not be empty: {self.name}")
        if self.old == self.new:
            raise ValueError(f"Mutation replacement must differ from original: {self.name}")
        if self.scope_end is not None and self.scope_start is None:
            raise ValueError(f"Mutation scope_end requires scope_start: {self.name}")
        if self.scope_start == "":
            raise ValueError(f"Mutation scope_start must not be empty: {self.name}")
        if self.scope_end == "":
            raise ValueError(f"Mutation scope_end must not be empty: {self.name}")

    @property
    def native_case(self) -> str:
        return self.case if self.case is not None else native_case(self.name)

    def apply(self, text: str) -> str:
        """Apply the mutation to LF-normalized text, enforcing a single match."""
        if self.scope_start is not None:
            if text.count(self.scope_start) != 1:
                raise RuntimeError(
                    f"Mutation scope start must match exactly one source location: {self.name}"
                )
            start = text.index(self.scope_start)
            if self.scope_end is not None:
                end = text.find(self.scope_end, start + len(self.scope_start))
                if end == -1:
                    raise RuntimeError(f"Mutation scope end not found: {self.name}")
            else:
                end = len(text)
            region = text[start:end]
            if region.count(self.old) != 1:
                raise RuntimeError(f"Mutation must match exactly one source location: {self.name}")
            return text[:start] + region.replace(self.old, self.new, 1) + text[end:]

        if text.count(self.old) != 1:
            raise RuntimeError(f"Mutation must match exactly one source location: {self.name}")
        return text.replace(self.old, self.new, 1)


@dataclass(frozen=True)
class ProcessResult:
    """Captured result from executing a build or verification process."""

    returncode: int
    output: str


class ProcessExecutor(Protocol):
    """Seam for executing commands and persisting their output logs."""

    def __call__(self, command: Sequence[str], log_path: Path) -> ProcessResult: ...


class ProcessTreeAdapter:
    """Production process-execution adapter wrapping process_tree.run."""

    def __init__(
        self,
        *,
        cwd: Path,
        timeout: float = 300.0,
        runner: Callable[..., subprocess.CompletedProcess[bytes]] = run_process,
    ) -> None:
        self.cwd = Path(cwd)
        self.timeout = timeout
        self.runner = runner

    def __call__(self, command: Sequence[str], log_path: Path) -> ProcessResult:
        try:
            result = self.runner(
                list(command),
                cwd=self.cwd,
                capture_output=True,
                timeout=self.timeout,
            )
        except subprocess.TimeoutExpired as error:
            partial = _as_bytes(error.stdout) + _as_bytes(error.stderr)
            try:
                log_path.write_bytes(partial)
            except OSError as log_error:
                print(f"Unable to retain partial timeout log: {log_error}", file=sys.stderr)
            raise
        output = _as_bytes(result.stdout) + _as_bytes(result.stderr)
        log_path.write_bytes(output)
        return ProcessResult(
            returncode=result.returncode,
            output=output.decode("utf-8", errors="replace"),
        )


class MutationTarget(Protocol):
    """Seam encapsulating build, rebuild, quarantine, case execution and detection."""

    @property
    def build_command(self) -> Sequence[str]: ...

    @property
    def rebuild_command(self) -> Sequence[str]: ...

    @property
    def quarantine_paths(self) -> Sequence[Path]: ...

    def case_command(self, case: str, *, log_path: Path) -> Sequence[str]: ...

    def verify_passing(
        self,
        case: str,
        result: ProcessResult,
        *,
        log_path: Path,
        phase: str,
    ) -> None: ...

    def verify_detected(
        self,
        spec: MutationSpec,
        result: ProcessResult,
        *,
        log_path: Path,
    ) -> int: ...


@dataclass(frozen=True)
class RuntimeTestsExeTarget:
    """Target adapter for DirectX11/RuntimeTests.vcxproj and RuntimeTests.exe."""

    root: Path
    exe: Path
    build_command: tuple[str, ...]
    rebuild_command: tuple[str, ...]

    def __post_init__(self) -> None:
        object.__setattr__(self, "root", Path(self.root).resolve())
        object.__setattr__(self, "exe", Path(self.exe).resolve())
        object.__setattr__(self, "build_command", tuple(self.build_command))
        object.__setattr__(self, "rebuild_command", tuple(self.rebuild_command))

    @classmethod
    def default(
        cls,
        root: Path,
        *,
        exe: Optional[Path] = None,
        project: str = "DirectX11/RuntimeTests.vcxproj",
        configuration: str = "Release",
        platform: str = "x64",
    ) -> RuntimeTestsExeTarget:
        root_path = Path(root).resolve()
        return cls(
            root=root_path,
            exe=exe or (root_path / ".quality" / "runtime-tests" / platform / configuration / "RuntimeTests.exe"),
            build_command=msbuild_command(
                root_path,
                project,
                configuration=configuration,
                platform=platform,
                target="Build",
            ),
            rebuild_command=msbuild_command(
                root_path,
                project,
                configuration=configuration,
                platform=platform,
                target="Rebuild",
            ),
        )

    @property
    def quarantine_paths(self) -> tuple[Path, ...]:
        return (self.exe,)

    def case_command(self, case: str, *, log_path: Path) -> tuple[str, ...]:
        del log_path
        return (str(self.exe), case)

    def verify_passing(
        self,
        case: str,
        result: ProcessResult,
        *,
        log_path: Path,
        phase: str,
    ) -> None:
        del log_path
        if result.returncode != 0:
            if phase == "baseline":
                raise RuntimeError(f"Baseline must pass before mutation: {case}")
            raise RuntimeError(f"Restored production behavior failed: {case}")

    def verify_detected(
        self,
        spec: MutationSpec,
        result: ProcessResult,
        *,
        log_path: Path,
    ) -> int:
        del log_path
        case = spec.native_case
        if result.returncode == 0 or f"RUN {case}" not in result.output:
            raise RuntimeError(f"Regression check did not detect mutation: {spec.name}")
        return result.returncode


@dataclass(frozen=True)
class ProxyFrameDllTarget:
    """Target adapter for DirectX11/DirectX11.vcxproj, d3d11.dll and run_proxy_frame_tests.py."""

    root: Path
    dll: Path
    test_exe: Path
    fixture_dll: Path
    build_command: tuple[str, ...]
    rebuild_command: tuple[str, ...]
    runner_script: str = "RuntimeTests/run_proxy_frame_tests.py"
    python_executable: str = sys.executable

    def __post_init__(self) -> None:
        object.__setattr__(self, "root", Path(self.root).resolve())
        object.__setattr__(self, "dll", Path(self.dll).resolve())
        object.__setattr__(self, "test_exe", Path(self.test_exe).resolve())
        object.__setattr__(self, "fixture_dll", Path(self.fixture_dll).resolve())
        object.__setattr__(self, "build_command", tuple(self.build_command))
        object.__setattr__(self, "rebuild_command", tuple(self.rebuild_command))

    @classmethod
    def default(
        cls,
        root: Path,
        *,
        dll: Optional[Path] = None,
        test_exe: Optional[Path] = None,
        fixture_dll: Optional[Path] = None,
        project: str = "DirectX11/DirectX11.vcxproj",
        configuration: str = "Release",
        platform: str = "x64",
    ) -> ProxyFrameDllTarget:
        root_path = Path(root).resolve()
        product_dir = "x32" if platform == "Win32" else platform
        return cls(
            root=root_path,
            dll=dll or (root_path / product_dir / configuration / "d3d11.dll"),
            test_exe=test_exe or (root_path / ".quality" / "proxy-frame" / platform / "ProxyFrameTests.exe"),
            fixture_dll=fixture_dll or (root_path / ".quality" / "proxy-frame" / platform / "FrameProxyFixture.dll"),
            build_command=msbuild_command(
                root_path,
                project,
                configuration=configuration,
                platform=platform,
                target="Build",
            ),
            rebuild_command=msbuild_command(
                root_path,
                project,
                configuration=configuration,
                platform=platform,
                target="Rebuild",
            ),
        )

    @property
    def quarantine_paths(self) -> tuple[Path, ...]:
        return (self.dll,)

    def case_output_dir(self, log_path: Path) -> Path:
        return log_path.with_suffix("")

    def case_command(self, case: str, *, log_path: Path) -> tuple[str, ...]:
        return (
            self.python_executable,
            self.runner_script,
            "--dll",
            str(self.dll),
            "--exe",
            str(self.test_exe),
            "--fixture",
            str(self.fixture_dll),
            "--case",
            case,
            "--output",
            str(self.case_output_dir(log_path)),
        )

    def verify_passing(
        self,
        case: str,
        result: ProcessResult,
        *,
        log_path: Path,
        phase: str,
    ) -> None:
        del log_path
        if result.returncode != 0:
            if phase == "baseline":
                raise RuntimeError(f"Baseline must pass before mutation: {case}")
            raise RuntimeError(f"Restored production behavior failed: {case}")

    def verify_detected(
        self,
        spec: MutationSpec,
        result: ProcessResult,
        *,
        log_path: Path,
    ) -> int:
        receipt_path = self.case_output_dir(log_path) / "results.json"
        try:
            receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            raise RuntimeError(
                f"Behavioral assertion must detect mutation: {spec.name} (unreadable receipt: {error})"
            ) from error
        if not isinstance(receipt, dict):
            raise RuntimeError(
                f"Behavioral assertion must detect mutation: {spec.name} (invalid receipt payload)"
            )
        receipt_exit_code = extract_receipt_exit_code(receipt, case=spec.native_case)
        if result.returncode == 0 or receipt_exit_code != 1 or "FAIL:" not in result.output:
            raise RuntimeError(f"Behavioral assertion must detect mutation: {spec.name}")
        return receipt_exit_code


@dataclass(frozen=True)
class SuiteConfig:
    """Immutable configuration for a mutation-testing suite run."""

    root: Path
    output_dir: Path
    target: MutationTarget
    mutations: tuple[MutationSpec, ...]
    extra_cases: tuple[str, ...] = ()
    timeout: float = 300.0
    exist_ok: bool = True
    success_message: str = "All mutations detected; restored production behavior passes."

    def __post_init__(self) -> None:
        object.__setattr__(self, "root", Path(self.root).resolve())
        object.__setattr__(self, "output_dir", Path(self.output_dir).resolve())
        object.__setattr__(self, "mutations", tuple(self.mutations))
        object.__setattr__(self, "extra_cases", tuple(self.extra_cases))
        if not self.mutations:
            raise ValueError("Mutation suite must contain at least one mutation")
        seen_names: set[str] = set()
        for spec in self.mutations:
            if spec.name in seen_names:
                raise ValueError(f"Duplicate mutation name: {spec.name}")
            seen_names.add(spec.name)


def unique_cases(
    mutations: Sequence[MutationSpec],
    extra_cases: Sequence[str] = (),
) -> tuple[str, ...]:
    """Deduplicate native verification cases while preserving first-seen order."""
    ordered: list[str] = []
    seen: set[str] = set()
    for case in [spec.native_case for spec in mutations] + list(extra_cases):
        if case not in seen:
            seen.add(case)
            ordered.append(case)
    return tuple(ordered)


def _write_evidence(output_dir: Path, evidence: Sequence[dict[str, Any]]) -> None:
    (output_dir / "results.json").write_text(
        json.dumps(list(evidence), indent=2) + "\n",
        encoding="utf-8",
    )


def _quarantine_artifacts(paths: Sequence[Path]) -> list[tuple[Path, OSError]]:
    failures: list[tuple[Path, OSError]] = []
    for path in paths:
        try:
            path.unlink(missing_ok=True)
        except OSError as error:
            failures.append((path, error))
            print(f"Unable to quarantine {path}: {error}", file=sys.stderr)
    return failures


def _restore_production(
    *,
    originals: dict[Path, bytes],
    cases: Sequence[str],
    evidence: Sequence[dict[str, Any]],
    config: SuiteConfig,
    executor: ProcessExecutor,
    original_failure: Optional[BaseException],
) -> None:
    try:
        restore_errors: list[BaseException] = []
        for path, content in originals.items():
            try:
                path.write_bytes(content)
            except BaseException as error:
                restore_errors.append(error)
        if restore_errors:
            raise restore_errors[0]

        _write_evidence(config.output_dir, evidence)

        if getattr(original_failure, "process_tree_cleanup_failed", False):
            raise RuntimeError(
                "Build descendants could not be stopped; refusing to trust build outputs"
            )

        # Never reuse intermediate objects from an interrupted mutant build.
        build_log = config.output_dir / "restored-build.log"
        build_result = executor(config.target.rebuild_command, build_log)
        if build_result.returncode != 0:
            raise RuntimeError("Restored production source did not build")

        for case in cases:
            restored_log = config.output_dir / f"{case}-restored.log"
            result = executor(
                config.target.case_command(case, log_path=restored_log),
                restored_log,
            )
            config.target.verify_passing(case, result, log_path=restored_log, phase="restored")
    except BaseException as restoration_failure:
        # A restored checkout must never retain a binary built from a mutant.
        failed_removals = _quarantine_artifacts(config.target.quarantine_paths)
        if original_failure is None:
            raise
        if failed_removals:
            untrusted = ", ".join(str(path) for path, _ in failed_removals)
            print(
                f"Cleanup failed ({restoration_failure}) and untrusted production artifacts could not be "
                f"quarantined: {untrusted}",
                file=sys.stderr,
            )
        else:
            print(
                f"Production binary quarantined after cleanup failure: {restoration_failure}",
                file=sys.stderr,
            )


def run_suite(
    config: SuiteConfig,
    *,
    executor: Optional[ProcessExecutor] = None,
) -> list[dict[str, Any]]:
    """Run baseline checks, apply/verify each mutation, and restore production."""
    if executor is None:
        executor = ProcessTreeAdapter(cwd=config.root, timeout=config.timeout)

    originals: dict[Path, bytes] = {}
    for spec in config.mutations:
        resolved = spec.path.resolve()
        if resolved not in originals:
            originals[resolved] = resolved.read_bytes()

    planned: list[tuple[MutationSpec, Path, bytes, bytes]] = []
    for spec in config.mutations:
        resolved = spec.path.resolve()
        original_bytes = originals[resolved]
        normalized = original_bytes.decode("utf-8").replace("\r\n", "\n")
        mutated_bytes = spec.apply(normalized).encode("utf-8")
        if mutated_bytes == original_bytes:
            raise RuntimeError(f"Mutation produced unchanged source bytes: {spec.name}")
        planned.append((spec, resolved, original_bytes, mutated_bytes))

    config.output_dir.mkdir(parents=True, exist_ok=config.exist_ok)

    cases = unique_cases(config.mutations, config.extra_cases)
    evidence: list[dict[str, Any]] = []
    workspace_mutated = False
    original_failure: Optional[BaseException] = None

    try:
        for case in cases:
            baseline_log = config.output_dir / f"{case}-baseline.log"
            baseline_result = executor(
                config.target.case_command(case, log_path=baseline_log),
                baseline_log,
            )
            config.target.verify_passing(
                case,
                baseline_result,
                log_path=baseline_log,
                phase="baseline",
            )

        for spec, resolved, original_bytes, mutated_bytes in planned:
            workspace_mutated = True
            resolved.write_bytes(mutated_bytes)
            inner_failure: Optional[BaseException] = None
            try:
                build_log = config.output_dir / f"{spec.name}-build.log"
                build_result = executor(config.target.build_command, build_log)
                if build_result.returncode != 0:
                    raise RuntimeError(f"Mutation must compile successfully: {spec.name}")

                mutant_log = config.output_dir / f"{spec.name}-mutant.log"
                mutant_result = executor(
                    config.target.case_command(spec.native_case, log_path=mutant_log),
                    mutant_log,
                )
                mutant_exit = config.target.verify_detected(
                    spec,
                    mutant_result,
                    log_path=mutant_log,
                )
                evidence.append(
                    {
                        "case": spec.native_case,
                        "mutation": spec.name,
                        "detected": True,
                        "baseline_exit": 0,
                        "mutant_exit": mutant_exit,
                        "original_sha256": hashlib.sha256(original_bytes).hexdigest(),
                        "mutant_sha256": hashlib.sha256(mutated_bytes).hexdigest(),
                    }
                )
                print(
                    f"Detected deliberate behavior break: {spec.name} (exit {mutant_exit})",
                    flush=True,
                )
            except BaseException as error:
                inner_failure = error
                raise
            finally:
                try:
                    resolved.write_bytes(original_bytes)
                except BaseException as restore_error:
                    if inner_failure is None:
                        raise
                    print(
                        f"Unable to restore {resolved} after failure: {restore_error}",
                        file=sys.stderr,
                    )
    except BaseException as error:
        original_failure = error
        raise
    finally:
        if workspace_mutated or original_failure is not None:
            _restore_production(
                originals=originals,
                cases=cases,
                evidence=evidence,
                config=config,
                executor=executor,
                original_failure=original_failure,
            )
        else:
            try:
                _write_evidence(config.output_dir, evidence)
            except BaseException as write_error:
                if original_failure is None:
                    raise
                print(f"Unable to write mutation evidence: {write_error}", file=sys.stderr)

    print(config.success_message, flush=True)
    return evidence
