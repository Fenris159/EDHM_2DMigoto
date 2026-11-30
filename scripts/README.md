# Scripts

| Script | Description |
|--------|-------------|
| `fetch-upstream.ps1` | Fetch `xxmi` / `3dmigoto`; optionally fast-forward `xxmi-base` |
| `version.ps1` | Read/bump `VERSION`, sync `version.h`, compute SemVer tags, sync `CURRENT_RELEASE_NOTES.md` |
| `publish-github-release.ps1` | Create draft, upload and verify all assets, and atomically publish a GitHub Release (immutable-release safe) |
| `write-edup-manifest.ps1` | Generate `edup-runtime.json` pinned to a release tag and DLL SHA256 |
| `update-vendor-cache.ps1` | Copy a built `d3d11.dll` into `vendor/edhm-runtime/` and `vendor/edup-runtime/` with metadata |
| `bootstrap-quality-tools.ps1` | Install pinned LLVM and PSScriptAnalyzer under the ignored `.quality/` directory |
| `quality.ps1` | Format, analyze, compile shaders, and strictly build maintained source |
| `sonar-local.ps1` | Run a real local MSVC Build Wrapper analysis against a dedicated SonarCloud branch |

```powershell
.\scripts\fetch-upstream.ps1
.\scripts\fetch-upstream.ps1 -UpdateBase -PushBase -ShowNew

.\scripts\version.ps1 -Action get
.\scripts\version.ps1 -Action bump-patch
.\scripts\version.ps1 -Action bump-minor -PreLabel rc
.\scripts\version.ps1 -Action bump-prerelease -PreLabel rc
.\scripts\version.ps1 -Action check-sync
.\scripts\version.ps1 -Action tag -Channel release
.\scripts\version.ps1 -Action tag -Channel prerelease -PreLabel rc
.\scripts\version.ps1 -Action sync-notes

.\scripts\update-vendor-cache.ps1 -DllPath 'dist\d3d11.dll' -Version 0.1.0 -Tag v0.1.0 -Channel release

.\scripts\bootstrap-quality-tools.ps1
.\scripts\quality.ps1 -Mode FormatCheck -Scope Changed
.\scripts\quality.ps1 -Mode PowerShell -Scope Changed
.\scripts\quality.ps1 -Mode Build -Scope All
.\scripts\quality.ps1 -Mode Shader -Scope All
```

See `docs/releasing.md`, `docs/code-quality.md`, and
`vendor/edhm-runtime/README.md`.
