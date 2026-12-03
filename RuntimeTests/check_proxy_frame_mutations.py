"""Deliberately break approved frame behaviors; restore and rebuild production."""

from __future__ import annotations

from pathlib import Path

from mutation_engine import MutationSpec, ProxyFrameDllTarget, SuiteConfig, run_suite


ROOT = Path(__file__).resolve().parent.parent


def get_mutations(root: Path = ROOT) -> tuple[MutationSpec, ...]:
    directx = root / "DirectX11"
    dxgi_path = directx / "HackerDXGI.cpp"
    coord_h = directx / "SwapChainFrameCoordinator.h"
    coord_cpp = directx / "SwapChainFrameCoordinator.cpp"
    return (
        MutationSpec(
            "flow--pre",
            coord_cpp,
            "\t\t\tchain_->RunFrameActions();\n\n\t\t\tif (profiling_)\n\t\t\t\tProfiling::end(&state,",
            "\t\t\t// Deliberate break: omit pre commands.\n\n\t\t\tif (profiling_)\n\t\t\t\tProfiling::end(&state,",
        ),
        MutationSpec(
            "flow--post",
            coord_cpp,
            "\t\t\tRunCommandList(chain_->mHackerDevice, chain_->mHackerContext, &G->post_present_command_list, nullptr, true);\n\n"
            "\t\t\tif (profiling_)\n\t\t\t\tProfiling::end(&state,",
            "\t\t\t// Deliberate break: omit post commands.\n\n"
            "\t\t\tif (profiling_)\n\t\t\t\tProfiling::end(&state,",
        ),
        MutationSpec(
            "flow--foreign",
            coord_h,
            "\t\tif (established_thread != 0 && established_thread != thread_id)\n\t\t\treturn false;",
            "\t\t// Deliberate break: accept another thread.",
        ),
        MutationSpec(
            "flow--secondary",
            coord_h,
            "\t\tif (!owner_slot_->TryClaim(chain, &newly_acquired))\n\t\t\treturn false;",
            "\t\t// Deliberate break: accept another chain.",
        ),
        MutationSpec(
            "controls--input",
            dxgi_path,
            "newEvent = DispatchInputEvents(mHackerDevice);",
            "newEvent = false;",
        ),
        MutationSpec(
            "controls--preset",
            dxgi_path,
            "CurrentTransition.UpdatePresets(mHackerDevice);",
            "// Deliberate break: leave presets stale.",
        ),
        MutationSpec(
            "controls--transition",
            dxgi_path,
            "CurrentTransition.UpdateTransitions(mHackerDevice);",
            "// Deliberate break: leave transitions stale.",
        ),
        MutationSpec(
            "controls--reload",
            dxgi_path,
            "// instead and we handle it now.\n\tif (G->gReloadConfigPending)\n\t\tReloadConfig(mHackerDevice);",
            "// instead and we handle it now.\n\tif (G->gReloadConfigPending)\n\t\tG->gReloadConfigPending = false;",
        ),
        MutationSpec(
            "flow--duplicate",
            coord_h,
            "\t\treturn thread_outer_chain != nullptr || state.active_outer_frames_.load(std::memory_order_acquire) != 0;",
            "\t\treturn thread_outer_chain == nullptr && state.active_outer_frames_.load(std::memory_order_acquire) == 0;",
        ),
        MutationSpec(
            "flow1--duplicate",
            coord_h,
            "\t\treturn thread_outer_chain != nullptr || state.active_outer_frames_.load(std::memory_order_acquire) != 0;",
            "\t\treturn thread_outer_chain == nullptr && state.active_outer_frames_.load(std::memory_order_acquire) == 0;",
        ),
    )


def build_config(root: Path = ROOT) -> SuiteConfig:
    resolved_root = Path(root).resolve()
    return SuiteConfig(
        root=resolved_root,
        output_dir=resolved_root / ".quality" / "proxy-frame-mutations",
        target=ProxyFrameDllTarget.default(resolved_root),
        mutations=get_mutations(resolved_root),
        extra_cases=("controls1",),
        exist_ok=False,
        success_message="All proxy frame mutations detected; clean production rebuilt and passes.",
    )


def main() -> None:
    run_suite(build_config())


if __name__ == "__main__":
    main()
