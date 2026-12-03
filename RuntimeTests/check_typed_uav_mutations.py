"""Prove the typed UAV guard regressions against compiled production mutations.

Run only in a disposable checkout, like check_mutations.py. The shared engine
restores exact source bytes, rebuilds production and quarantines unsafe binaries.
"""

from __future__ import annotations

from pathlib import Path

from mutation_engine import MutationSpec, RuntimeTestsExeTarget, SuiteConfig, run_suite


ROOT = Path(__file__).resolve().parent.parent


def get_mutations(root: Path = ROOT) -> tuple[MutationSpec, ...]:
    directx = root / "DirectX11"
    scanner = directx / "TypedUavLoadGuard.cpp"
    device = directx / "HackerDevice.cpp"
    context = directx / "HackerContext.cpp"
    commands = directx / "CommandList.cpp"
    view_resolver = directx / "ResourceViewResolver.cpp"
    return (
        MutationSpec(
            "typed-uav-scan",
            scanner,
            "additionalFormats = 0x800",
            "additionalFormats = 0x100",
        ),
        MutationSpec(
            "typed-uav-malformed",
            scanner,
            "word(bytes, 0) != dxbc || word(bytes, 5) != 1",
            "word(bytes, 5) != 1",
        ),
        MutationSpec(
            "typed-uav-formats",
            scanner,
            "return !IsConcreteTypedUav(desc) || SupportsFormat(desc.Format);",
            "return IsConcreteTypedUav(desc) || SupportsFormat(desc.Format);",
        ),
        MutationSpec(
            "typed-uav-compute",
            scanner,
            "return skip;\n}\n\nvoid TypedUavLoadGuard::ForgetShaderLocked",
            "return skip && !compute;\n}\n\nvoid TypedUavLoadGuard::ForgetShaderLocked",
        ),
        MutationSpec(
            "typed-uav-mixed",
            scanner,
            "uint64_t{1} << slot : ~uint64_t{0}",
            "~uint64_t{0} : ~uint64_t{0}",
        ),
        MutationSpec(
            "typed-uav-pixel",
            context,
            "!data.call_info.skip && ShouldSkipTypedUavLoad(false)",
            "!data.call_info.skip && ShouldSkipTypedUavLoad(true)",
        ),
        MutationSpec(
            "typed-uav-effective",
            scanner,
            "tracked_stage ? InspectTypedUavLoads(bytecode, length)",
            "tracked_stage && mGuardArmed.load(std::memory_order_relaxed) ? InspectTypedUavLoads(bytecode, length)",
        ),
        MutationSpec(
            "typed-uav-lifetime",
            device,
            "TypedUavLoadGuard::ForgetShaderLocked(handle);",
            "(void)handle;",
        ),
        MutationSpec(
            "typed-uav-commands--submission",
            commands,
            "state->mHackerContext->ShouldSkipTypedUavLoad(compute)",
            "state->mHackerContext->ShouldSkipTypedUavLoad(!compute)",
        ),
        MutationSpec(
            "typed-uav-commands--creation",
            commands,
            "guardDevice->GetTypedUavGuard().RecordShaderOutcome(hr, cs, cs_bytecode->GetBufferPointer()",
            "guardDevice->GetTypedUavGuard().RecordShaderOutcome(hr, nullptr, cs_bytecode->GetBufferPointer()",
        ),
        MutationSpec(
            "typed-uav-commands--uav",
            view_resolver,
            "hacker_device->GetTypedUavGuard().ObserveUnorderedAccessView(view);",
            "(void)view;",
        ),
        MutationSpec(
            "typed-uav-replacement",
            device,
            "mTypedUavGuard.RecordShaderOutcome(hr, *ppShader, replaceShader, replaceShaderSize, shaderType, hash);",
            "mTypedUavGuard.RecordShaderOutcome(hr, *ppShader, pShaderBytecode, BytecodeLength, shaderType, hash);",
        ),
        MutationSpec(
            "typed-uav-deferred",
            context,
            "if (!mHackerDevice || !mHackerDevice->GetTypedUavGuard().IsActive())",
            "if (!mHackerDevice || !mHackerDevice->GetTypedUavGuard().IsActive() || "
            "mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED)",
        ),
        MutationSpec(
            "typed-uav-duplicate",
            scanner,
            "const auto info = tracked_stage ? InspectTypedUavLoads(bytecode, length)",
            "CleanupShaderMaps(shader);\n\tconst auto info = tracked_stage ? InspectTypedUavLoads(bytecode, length)",
        ),
    )


def build_config(root: Path = ROOT) -> SuiteConfig:
    resolved_root = Path(root).resolve()
    return SuiteConfig(
        root=resolved_root,
        output_dir=resolved_root / ".quality" / "typed-uav-mutations",
        target=RuntimeTestsExeTarget.default(resolved_root),
        mutations=get_mutations(resolved_root),
    )


def main() -> None:
    run_suite(build_config())


if __name__ == "__main__":
    main()
