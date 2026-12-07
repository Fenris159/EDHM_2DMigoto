## EDHM_2DMigoto 2.0.0-rc.1

Package build for Elite Dangerous HUD Mod (EDHM).
Built from this repository's automated release workflow.
## [2.0.0-rc.1] - 2026-12-07

This release candidate includes the runtime changes developed since v0.1.9,
including the changes recorded under 1.0.0.

### Changed

- Slimmed the Direct3D 11 runtime by removing unused Direct3D 9, stereo, and
  NVAPI code and reducing the DirectXTK components linked into the DLL.
- Reduced startup and configuration reload work by indexing INI sections and
  reusing shader regex match data. The runtime also skips unused work during
  ordinary drawing, resource copies, and presentation.
- Reduced per-frame input polling by sharing key state across bindings. The
  overlay creates its graphics resources when a notice, hunting, or profiling
  needs to draw.

### Fixed

- Preserve D3D11 device and context wrapper lifetimes across interface queries
  and final releases. If device hook installation fails, the runtime falls
  back to the wrapper.
- Keep Frame Analysis available with `hunting=2`. Enabling hunting through
  a live reload populates metadata for resources that already exist.
- Refresh deferred shader checks after `reload_fixes` and clear the tracked
  compute shader when the context is reset.
- Apply input-layout format and offset changes before the draw that uses them.
  Keep spatial buffer reads current when custom resources share backing data.
- Skip draws and dispatches that would read unsupported typed UAV formats,
  including work submitted through command lists.
---
Full project history: [CHANGELOG.md](https://github.com/Fenris159/EDHM_2DMigoto/blob/HEAD/CHANGELOG.md)
