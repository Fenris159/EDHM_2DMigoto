#requires -Version 5.1
<#
.SYNOPSIS
  Read / bump VERSION, keep version.h in sync, and compute SemVer release tags.

.EXAMPLE
  .\scripts\version.ps1 -Action get
  .\scripts\version.ps1 -Action bump-patch
  .\scripts\version.ps1 -Action bump-minor -PreLabel rc
  .\scripts\version.ps1 -Action bump-prerelease -PreLabel rc
  .\scripts\version.ps1 -Action check-sync
  .\scripts\version.ps1 -Action tag -Channel release
  .\scripts\version.ps1 -Action tag -Channel prerelease -PreLabel rc
#>
[CmdletBinding()]
param(
    [ValidateSet(
        'get',
        'bump-major',
        'bump-minor',
        'bump-patch',
        'bump-prerelease',
        'start-prerelease',
        'sync-version-header',
        'check-sync',
        'tag',
        'sync-notes'
    )]
    [string] $Action = 'get',

    [ValidateSet('release', 'prerelease')]
    [string] $Channel = 'release',

    [ValidateSet('', 'alpha', 'beta', 'rc')]
    [string] $PreLabel = '',

    [string] $RepoRoot = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (-not $RepoRoot) {
    if ($PSScriptRoot) {
        $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
    }
    else {
        $RepoRoot = (Get-Location).Path
    }
}
$versionFile = Join-Path $RepoRoot 'VERSION'
$versionHeaderFile = Join-Path $RepoRoot 'version.h'
$changelogFile = Join-Path $RepoRoot 'CHANGELOG.md'
$notesFile = Join-Path $RepoRoot 'CURRENT_RELEASE_NOTES.md'
$utf8NoBom = [System.Text.UTF8Encoding]::new($false)

$preLabelRank = @{
    alpha = 1
    beta  = 2
    rc    = 3
}

function Read-VersionRaw {
    if (-not (Test-Path -LiteralPath $versionFile)) {
        throw "VERSION file not found: $versionFile"
    }
    return (Get-Content -LiteralPath $versionFile -Raw).Trim()
}

function Parse-SemVer {
    param([Parameter(Mandatory)][string] $Raw)
    # X.Y.Z or X.Y.Z-label.N
    if ($Raw -notmatch '^(?<maj>\d+)\.(?<min>\d+)\.(?<pat>\d+)(?:-(?<pre>[a-zA-Z]+)\.(?<pren>\d+))?$') {
        throw "VERSION '$Raw' is not valid SemVer for this project (expected X.Y.Z or X.Y.Z-label.N)"
    }
    $preLabelValue = if ($Matches.ContainsKey('pre') -and $Matches['pre']) { $Matches['pre'].ToLowerInvariant() } else { $null }
    $preNumberValue = if ($Matches.ContainsKey('pren') -and $Matches['pren']) { [int]$Matches['pren'] } else { $null }
    return [pscustomobject]@{
        Major        = [int]$Matches['maj']
        Minor        = [int]$Matches['min']
        Patch        = [int]$Matches['pat']
        PreLabel     = $preLabelValue
        PreNumber    = $preNumberValue
        Core         = "$($Matches['maj']).$($Matches['min']).$($Matches['pat'])"
        Raw          = $Raw
        IsPrerelease = [bool]$preLabelValue
    }
}

function Format-SemVer {
    param($V, [string] $ForcePreLabel, [nullable[int]] $ForcePreNumber)
    $core = "$($V.Major).$($V.Minor).$($V.Patch)"
    $label = if ($ForcePreLabel) { $ForcePreLabel } else { $V.PreLabel }
    $num = if ($null -ne $ForcePreNumber) { $ForcePreNumber } else { $V.PreNumber }
    if ($label -and $null -ne $num) { return "$core-$label.$num" }
    return $core
}

function Write-Version {
    param([string] $Value)
    [System.IO.File]::WriteAllText($versionFile, ($Value.Trim() + "`n"), $utf8NoBom)
}

function Read-VersionHeader {
    if (-not (Test-Path -LiteralPath $versionHeaderFile)) {
        return $null
    }
    $content = [System.IO.File]::ReadAllText($versionHeaderFile)
    $majMatch = [regex]::Match($content, '(?m)^#define\s+VERSION_MAJOR\s+(\d+)\s*$')
    $minMatch = [regex]::Match($content, '(?m)^#define\s+VERSION_MINOR\s+(\d+)\s*$')
    $revMatch = [regex]::Match($content, '(?m)^#define\s+VERSION_REVISION\s+(\d+)\s*$')
    if (-not ($majMatch.Success -and $minMatch.Success -and $revMatch.Success)) {
        throw "Could not parse VERSION_MAJOR / VERSION_MINOR / VERSION_REVISION in $versionHeaderFile"
    }
    $maj = [int]$majMatch.Groups[1].Value
    $min = [int]$minMatch.Groups[1].Value
    $rev = [int]$revMatch.Groups[1].Value
    return [pscustomobject]@{
        Major = $maj
        Minor = $min
        Patch = $rev
        Core  = "$maj.$min.$rev"
    }
}

function Sync-VersionHeader {
    param([Parameter(Mandatory)] $V)
    if (-not (Test-Path -LiteralPath $versionHeaderFile)) {
        return
    }
    $current = Read-VersionHeader
    $targetCore = "$($V.Major).$($V.Minor).$($V.Patch)"
    if ($current.Core -eq $targetCore) {
        return
    }
    $content = [System.IO.File]::ReadAllText($versionHeaderFile)
    $updated = [regex]::Replace($content, '(?m)^(#define\s+VERSION_MAJOR\s+)\d+([ \t]*\r?)$', "`${1}$($V.Major)`${2}")
    $updated = [regex]::Replace($updated, '(?m)^(#define\s+VERSION_MINOR\s+)\d+([ \t]*\r?)$', "`${1}$($V.Minor)`${2}")
    $updated = [regex]::Replace($updated, '(?m)^(#define\s+VERSION_REVISION\s+)\d+([ \t]*\r?)$', "`${1}$($V.Patch)`${2}")
    [System.IO.File]::WriteAllText($versionHeaderFile, $updated, $utf8NoBom)

    $verified = Read-VersionHeader
    if ($verified.Core -ne $targetCore) {
        throw "Failed to synchronize $versionHeaderFile to $targetCore (got $($verified.Core))"
    }
}

function Find-ChangelogSectionStart {
    param(
        [Parameter(Mandatory)]
        [AllowEmptyString()]
        [string[]] $Lines,
        [Parameter(Mandatory)]
        [string[]] $CandidateHeadings
    )
    foreach ($heading in $CandidateHeadings) {
        if (-not $heading) { continue }
        $pattern = "^## \[$([regex]::Escape($heading))\]"
        for ($i = 0; $i -lt $Lines.Count; $i++) {
            if ($Lines[$i] -match $pattern) { return $i }
        }
    }
    for ($i = 0; $i -lt $Lines.Count; $i++) {
        if ($Lines[$i] -match '^## \[Unreleased\]') { return $i }
    }
    return -1
}

function Find-ChangelogSectionEnd {
    param(
        [Parameter(Mandatory)]
        [AllowEmptyString()]
        [string[]] $Lines,
        [Parameter(Mandatory)] [int] $Start
    )
    for ($i = $Start + 1; $i -lt $Lines.Count; $i++) {
        if ($Lines[$i] -match '^## \[' -or $Lines[$i] -match '^\[[^\]]+\]:\s*https?://') {
            return $i
        }
    }
    return $Lines.Count
}

function Sync-ReleaseNotes {
    param(
        [Parameter(Mandatory)] [string] $DisplayVersion,
        [Parameter(Mandatory)] [string[]] $CandidateHeadings
    )
    if (-not (Test-Path -LiteralPath $changelogFile)) {
        Write-Warning "CHANGELOG.md missing; leaving CURRENT_RELEASE_NOTES.md unchanged"
        return
    }
    $lines = Get-Content -LiteralPath $changelogFile
    $start = Find-ChangelogSectionStart -Lines $lines -CandidateHeadings $CandidateHeadings
    if ($start -lt 0) {
        Write-Warning "Could not find changelog section for $DisplayVersion"
        return
    }
    $end = Find-ChangelogSectionEnd -Lines $lines -Start $start
    $body = ($lines[$start..($end - 1)] -join "`n").Trim()
    $headerLines = @(
        "## EDHM_2DMigoto $DisplayVersion",
        '',
        'Package build for Elite Dangerous HUD Mod (EDHM).',
        'Built from this repository''s automated release workflow.'
    )
    $footerLines = @(
        '---',
        'Full project history: [CHANGELOG.md](https://github.com/Fenris159/EDHM_2DMigoto/blob/HEAD/CHANGELOG.md)'
    )
    $content = (($headerLines -join "`n") + "`n" + $body + "`n" + ($footerLines -join "`n") + "`n") -replace "`r`n", "`n"
    if (Test-Path -LiteralPath $notesFile) {
        $current = [System.IO.File]::ReadAllText($notesFile).Replace("`r`n", "`n")
        if ($current -ceq $content) {
            Write-Output "CURRENT_RELEASE_NOTES.md already matches CHANGELOG section [$DisplayVersion]"
            return
        }
    }
    [System.IO.File]::WriteAllText($notesFile, $content, $utf8NoBom)
    Write-Output "Updated CURRENT_RELEASE_NOTES.md from CHANGELOG section [$DisplayVersion]"
}

$raw = Read-VersionRaw
$v = Parse-SemVer $raw

switch ($Action) {
    'get' {
        Write-Output $v.Raw
    }
    'bump-major' {
        $v.Major++
        $v.Minor = 0
        $v.Patch = 0
        $v.PreLabel = if ($PreLabel) { $PreLabel } else { $null }
        $v.PreNumber = if ($PreLabel) { 1 } else { $null }
        $out = Format-SemVer $v
        Write-Version $out
        Sync-VersionHeader -V $v
        Write-Output $out
    }
    'bump-minor' {
        $v.Minor++
        $v.Patch = 0
        $v.PreLabel = if ($PreLabel) { $PreLabel } else { $null }
        $v.PreNumber = if ($PreLabel) { 1 } else { $null }
        $out = Format-SemVer $v
        Write-Version $out
        Sync-VersionHeader -V $v
        Write-Output $out
    }
    'bump-patch' {
        $v.Patch++
        $v.PreLabel = if ($PreLabel) { $PreLabel } else { $null }
        $v.PreNumber = if ($PreLabel) { 1 } else { $null }
        $out = Format-SemVer $v
        Write-Version $out
        Sync-VersionHeader -V $v
        Write-Output $out
    }
    'bump-prerelease' {
        if (-not $v.IsPrerelease) {
            # Standard SemVer: bumping prerelease from a clean release advances patch first (0.1.9 -> 0.1.10-rc.1).
            $targetLabel = if ($PreLabel) { $PreLabel } else { 'beta' }
            $v.Patch++
            $out = Format-SemVer $v -ForcePreLabel $targetLabel -ForcePreNumber 1
        }
        else {
            $targetLabel = if ($PreLabel) { $PreLabel } else { $v.PreLabel }
            if ($targetLabel -eq $v.PreLabel) {
                $out = Format-SemVer $v -ForcePreLabel $targetLabel -ForcePreNumber ($v.PreNumber + 1)
            }
            else {
                $currentRank = if ($preLabelRank.ContainsKey($v.PreLabel)) { $preLabelRank[$v.PreLabel] } else { 0 }
                $targetRank = $preLabelRank[$targetLabel]
                if ($targetRank -lt $currentRank) {
                    throw "Cannot downgrade pre-release label from '$($v.PreLabel)' to '$targetLabel' on core $($v.Core). Use bump-patch, bump-minor, or bump-major to start a new pre-release series."
                }
                $out = Format-SemVer $v -ForcePreLabel $targetLabel -ForcePreNumber 1
            }
        }
        Write-Version $out
        Sync-VersionHeader -V $v
        Write-Output $out
    }
    'start-prerelease' {
        if (-not $PreLabel) {
            throw 'Specify -PreLabel (alpha, beta, or rc) when starting a pre-release on the current core version.'
        }
        if ($v.IsPrerelease) {
            throw "VERSION '$($v.Raw)' is already a pre-release. Use -Action bump-prerelease to advance it."
        }
        $out = Format-SemVer $v -ForcePreLabel $PreLabel -ForcePreNumber 1
        Write-Version $out
        Sync-VersionHeader -V $v
        Write-Output $out
    }
    'sync-version-header' {
        Sync-VersionHeader -V $v
        Write-Output $v.Core
    }
    'check-sync' {
        $hdr = Read-VersionHeader
        if ($null -ne $hdr -and $hdr.Core -ne $v.Core) {
            throw "VERSION core ($($v.Core)) does not match version.h ($($hdr.Core)). Run scripts/version.ps1 -Action sync-version-header."
        }
        Write-Output "VERSION=$($v.Raw) version.h=$($v.Core)"
    }
    'tag' {
        if ($Channel -eq 'release') {
            # Release tags are always clean X.Y.Z
            $tagVer = $v.Core
            if ($v.IsPrerelease) {
                Write-Warning "VERSION is pre-release ($($v.Raw)); release tag will use core $tagVer"
            }
            $tag = "v$tagVer"
            Write-Output $tag
            if ($env:GITHUB_OUTPUT) {
                "version=$tagVer" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
                "core_version=$($v.Core)" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
                "tag=$tag" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
                "prerelease=false" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            }
        }
        else {
            if (-not $v.IsPrerelease) {
                $effectiveLabel = if ($PreLabel) { $PreLabel } else { 'beta' }
                $tagVer = Format-SemVer $v -ForcePreLabel $effectiveLabel -ForcePreNumber 1
            }
            else {
                $tagVer = $v.Raw
            }
            $tag = "v$tagVer"
            Write-Output $tag
            if ($env:GITHUB_OUTPUT) {
                "version=$tagVer" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
                "core_version=$($v.Core)" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
                "tag=$tag" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
                "prerelease=true" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            }
        }
    }
    'sync-notes' {
        $candidates = if ($v.IsPrerelease) { @($v.Raw, $v.Core) } else { @($v.Core) }
        Sync-ReleaseNotes -DisplayVersion $v.Raw -CandidateHeadings $candidates
    }
}
