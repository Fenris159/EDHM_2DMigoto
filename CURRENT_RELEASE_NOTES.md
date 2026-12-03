## EDHM_2DMigoto 1.0.0

Package build for Elite Dangerous HUD Mod (EDHM).
Built from this repository's automated release workflow.
## [1.0.0] - 2026-12-03

### Changed

- Deepened `DirectX11` runtime module boundaries without changing user-facing INI
  or EDHM/EDUP compatibility contracts:
  - Extracted `SwapChainFrameCoordinator` / `SwapChainFrameCoordinatorCore` to
    own primary swap-chain frame election, per-thread outer-Present nesting,
    and unified `Present`/`Present1` execution.
  - Extracted `TypedUavLoadGuard` for typed-UAV capability classification,
    shader metadata ownership, and compute/pixel draw-skip decisions.
  - Extracted `PoolPreviewOverlay`, `ResourceViewResolver`,
    `PersistentSettingsStore`, `ConfigurationSession`, `FeatureLevelPolicy`,
    `ScopedQuirkProtection`, and shared `VtableHookHelper` utilities across
    device/context creation, hooking, resource copy/clear, and INI reload paths.
- Consolidated native and Python runtime regression harnesses (`ProductHarness.h`,
  `product_dll_runner.py`, `mutation_engine.py`) with unified test discovery in
  CI.

### Fixed

- Automatically skip pixel draws and compute dispatches that read unsupported
  typed UAV formats, including command-list submissions. Keep the crash guard
  active with fixes disabled and log device support and rejected shader creation.
- Ensure hooked-mode `ID3D11DeviceContext`/`ID3D11DeviceContext1`
  `QueryInterface` aliases are registered and retired cleanly across both
  native-detour and direct wrapper final releases, and roll back partial
  `HookedContext` vtable hook installations safely on failure.
- Reuse the single runtime `TLS` record for outer-Present nesting with a
  lock-free per-thread cross-chain fallback when TLS publication is unavailable,
  and prevent rejected secondary swap chains from pinning thread affinity before
  acquiring ownership.
- Resolve custom shader paths from the active configuration directory with
  explicit `MAX_PATH` bounds checks, keep internal pool templates out of saved
  persistent variables, and make persistent-variable registration and reload
  locking exception-safe.

### Added

- In-process `SwapChainFrameCoordinatorCore` regression tests, mutation-engine
  cleanup/quarantine unit tests, and automatic Python/native test discovery in
  `runtime-tests.yml`.
---
Full project history: [CHANGELOG.md](https://github.com/Fenris159/EDHM_2DMigoto/blob/HEAD/CHANGELOG.md)
