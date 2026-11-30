#requires -Version 5.1
<#
.SYNOPSIS
  Create, populate, verify, and publish a GitHub Release safely under Immutable Releases.

.DESCRIPTION
  GitHub Immutable Releases lock the tag and assets the instant a release is
  published. This script ALWAYS creates the release as a draft first, uploads
  the explicit asset list, verifies every uploaded asset's name, upload state,
  and byte size via the GitHub API, and only then publishes the draft (unless
  -Draft is specified). If any upload or verification step fails before
  publication, the draft release is deleted (and optionally the unpublished
  remote tag) so no broken release or locked tag is left behind.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $Repository,

    [Parameter(Mandatory)]
    [string] $Tag,

    [Parameter(Mandatory)]
    [string] $TargetCommitish,

    [Parameter(Mandatory)]
    [string] $Title,

    [Parameter(Mandatory)]
    [string] $NotesFile,

    [Parameter(Mandatory)]
    [string[]] $Assets,

    [switch] $Prerelease,

    [switch] $Draft,

    [switch] $VerifyTag,

    [switch] $CleanupTagOnFailure,

    [string] $GhCommand = 'gh',

    [string] $GitCommand = 'git',

    [int] $DiscoveryRetries = 5,

    [int] $DiscoveryDelaySeconds = 2
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$utf8NoBom = [System.Text.UTF8Encoding]::new($false)
if (-not $env:GH_NO_UPDATE_NOTIFIER) {
    $env:GH_NO_UPDATE_NOTIFIER = '1'
}

function Invoke-ExternalCommand {
    param(
        [Parameter(Mandatory)]
        [string] $Command,

        [Parameter(Mandatory)]
        [string[]] $Arguments
    )

    $stderrFile = [System.IO.Path]::GetTempFileName()
    $previousPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $rawStdout = & $Command @Arguments 2>$stderrFile
        $exitCode = $LASTEXITCODE
        $stderrText = if (Test-Path -LiteralPath $stderrFile) {
            [System.IO.File]::ReadAllText($stderrFile).Trim()
        }
        else {
            ''
        }
    }
    finally {
        $ErrorActionPreference = $previousPreference
        Remove-Item -LiteralPath $stderrFile -Force -ErrorAction SilentlyContinue
    }

    $lines = @()
    foreach ($entry in @($rawStdout)) {
        if ($null -ne $entry) {
            $lines += $entry.ToString()
        }
    }

    $stdoutText = ($lines -join "`n").Trim()
    $combinedParts = @()
    if ($stdoutText) { $combinedParts += $stdoutText }
    if ($stderrText) { $combinedParts += $stderrText }

    return [pscustomobject]@{
        ExitCode     = $exitCode
        Lines        = $lines
        Text         = $stdoutText
        Stderr       = $stderrText
        CombinedText = ($combinedParts -join "`n").Trim()
    }
}

function Find-ReleasesForTag {
    param(
        [Parameter(Mandatory)]
        [string] $Repo,

        [Parameter(Mandatory)]
        [string] $TagName
    )

    $listResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
        'api',
        '--paginate',
        "repos/$Repo/releases?per_page=100",
        '--jq',
        '.[] | "\(.id)\t\(.draft)\t\(.prerelease)\t\(.tag_name)\t\(.html_url)"'
    )
    if ($listResult.ExitCode -ne 0) {
        throw "Failed to list releases for $Repo (exit $($listResult.ExitCode)): $($listResult.CombinedText)"
    }

    $matchesFound = @()
    foreach ($line in $listResult.Lines) {
        if (-not $line) { continue }
        $parts = $line -split "`t", 5
        if ($parts.Count -lt 5) { continue }
        if ($parts[3] -eq $TagName) {
            $matchesFound += [pscustomobject]@{
                Id         = [int64]$parts[0]
                Draft      = ($parts[1] -eq 'true')
                Prerelease = ($parts[2] -eq 'true')
                TagName    = $parts[3]
                HtmlUrl    = $parts[4]
            }
        }
    }

    return $matchesFound
}

function Invoke-RollbackCleanup {
    param(
        [string] $Repo,
        [string] $TagName,
        [nullable[int64]] $DraftReleaseId,
        [bool] $LookupDraft,
        [bool] $DeleteTag,
        [string] $GitExe = 'git'
    )

    $idToDelete = $DraftReleaseId
    if ($null -eq $idToDelete -and $LookupDraft) {
        try {
            $existingDrafts = @(Find-ReleasesForTag -Repo $Repo -TagName $TagName | Where-Object { $_.Draft })
            if ($existingDrafts.Count -eq 1) {
                $idToDelete = $existingDrafts[0].Id
            }
            elseif ($existingDrafts.Count -gt 1) {
                Write-Warning "Found $($existingDrafts.Count) draft releases for tag '$TagName' during rollback; skipping automatic draft deletion."
            }
        }
        catch {
            Write-Warning "Could not look up draft release during rollback: $_"
        }
    }

    if ($null -ne $idToDelete) {
        $inspectResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
            'api',
            "repos/$Repo/releases/$idToDelete"
        )
        if ($inspectResult.ExitCode -ne 0) {
            if ($inspectResult.CombinedText -match '404|Not Found') {
                Write-Host "Draft release id=$idToDelete is already absent."
            }
            else {
                Write-Warning "Could not verify whether release id=$idToDelete is still a draft (exit $($inspectResult.ExitCode): $($inspectResult.CombinedText)); refusing to delete release or tag."
                return
            }
        }
        else {
            if ([string]::IsNullOrWhiteSpace($inspectResult.Text)) {
                Write-Warning "Empty response inspecting release id=$idToDelete; refusing to delete release or tag."
                return
            }
            $currentRelease = $inspectResult.Text | ConvertFrom-Json
            if ($currentRelease.draft -ne $true) {
                Write-Warning "Release id=$idToDelete for tag '$TagName' is already published; refusing to delete release or tag during rollback."
                return
            }
            Write-Warning "Rolling back unpublished draft release id=$idToDelete for tag '$TagName'..."
            $delResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
                'api',
                '--method', 'DELETE',
                "repos/$Repo/releases/$idToDelete"
            )
            if ($delResult.ExitCode -ne 0) {
                Write-Warning "Failed to delete draft release id=$idToDelete (exit $($delResult.ExitCode)): $($delResult.CombinedText)"
            }
            else {
                Write-Host "Deleted unpublished draft release id=$idToDelete."
            }
        }
    }

    if ($DeleteTag) {
        Write-Warning "Rolling back unpublished remote tag '$TagName'..."
        $pushDelResult = Invoke-ExternalCommand -Command $GitExe -Arguments @(
            'push', 'origin', ":refs/tags/$TagName"
        )
        if ($pushDelResult.ExitCode -ne 0) {
            Write-Warning "Failed to delete remote tag '$TagName' (exit $($pushDelResult.ExitCode)): $($pushDelResult.CombinedText)"
        }
        else {
            Write-Host "Deleted unpublished remote tag '$TagName'."
        }
        $localDelResult = Invoke-ExternalCommand -Command $GitExe -Arguments @(
            'tag', '-d', $TagName
        )
        if ($localDelResult.ExitCode -eq 0) {
            Write-Host "Deleted local tag '$TagName'."
        }
    }
}

# 0. Pre-verify local inputs before any GitHub API calls.
if (-not (Test-Path -LiteralPath $NotesFile -PathType Leaf)) {
    throw "Release notes file not found: $NotesFile"
}
$resolvedNotesFile = (Resolve-Path -LiteralPath $NotesFile).Path
if ((Get-Item -LiteralPath $resolvedNotesFile).Length -eq 0) {
    throw "Release notes file is empty: $resolvedNotesFile"
}

if (-not $Assets -or $Assets.Count -eq 0) {
    throw 'At least one release asset must be specified.'
}

$expectedAssets = [ordered]@{}
$resolvedAssetPaths = @()
foreach ($assetPath in $Assets) {
    if (-not (Test-Path -LiteralPath $assetPath -PathType Leaf)) {
        throw "Release asset not found: $assetPath"
    }
    $item = Get-Item -LiteralPath $assetPath
    if ($item.Length -le 0) {
        throw "Release asset is empty (0 bytes): $($item.FullName)"
    }
    if ($expectedAssets.Contains($item.Name)) {
        throw "Duplicate release asset filename: $($item.Name)"
    }
    $expectedAssets[$item.Name] = [int64]$item.Length
    $resolvedAssetPaths += $item.FullName
}

# 1. Confirm no published or draft release already exists for this tag.
$byTagResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
    'api',
    "repos/$Repository/releases/tags/$Tag"
)
if ($byTagResult.ExitCode -eq 0) {
    throw "A published GitHub release already exists for tag '$Tag' in $Repository. Immutable releases cannot be modified or overwritten."
}
if ($byTagResult.CombinedText -notmatch '404|Not Found') {
    throw "Failed to check existing release for tag '$Tag' (exit $($byTagResult.ExitCode)): $($byTagResult.CombinedText)"
}

$existingForTag = @(Find-ReleasesForTag -Repo $Repository -TagName $Tag)
if ($existingForTag.Count -gt 0) {
    $summary = ($existingForTag | ForEach-Object { "id=$($_.Id) draft=$($_.Draft)" }) -join ', '
    throw "A GitHub release already exists for tag '$Tag' in $Repository ($summary). Delete or resolve the existing release first."
}

# 2. Optionally verify remote tag exists before creating the draft release.
if ($VerifyTag) {
    $refResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
        'api',
        "repos/$Repository/git/ref/tags/$Tag"
    )
    if ($refResult.ExitCode -ne 0) {
        throw "Remote tag '$Tag' does not exist in $Repository (exit $($refResult.ExitCode)): $($refResult.CombinedText)"
    }
}

$draftId = $null
$draftUrl = ''
$createAttempted = $false
$releasePublished = $false
$patchPayloadPath = $null

try {
    # 3. ALWAYS create as a draft first and upload all explicit assets while mutable.
    $createArgs = @(
        'release', 'create',
        '--repo', $Repository,
        '--draft',
        '--target', $TargetCommitish,
        '--title', $Title,
        '--notes-file', $resolvedNotesFile
    )
    if ($Prerelease) {
        $createArgs += '--prerelease'
    }
    if ($VerifyTag) {
        $createArgs += '--verify-tag'
    }
    $createArgs += @('--', $Tag) + $resolvedAssetPaths

    Write-Host "Creating draft release '$Title' for tag '$Tag' ($($resolvedAssetPaths.Count) assets, prerelease=$([bool]$Prerelease))..."
    $createAttempted = $true
    $createResult = Invoke-ExternalCommand -Command $GhCommand -Arguments $createArgs
    if ($createResult.ExitCode -ne 0) {
        throw "gh release create --draft failed (exit $($createResult.ExitCode)): $($createResult.CombinedText)"
    }
    if ($createResult.Text) {
        Write-Host $createResult.Text
    }

    # 4. Locate the exact draft release we just created.
    $draftMatch = $null
    for ($attempt = 1; $attempt -le $DiscoveryRetries; $attempt++) {
        $drafts = @(Find-ReleasesForTag -Repo $Repository -TagName $Tag | Where-Object { $_.Draft })
        if ($drafts.Count -eq 1) {
            $draftMatch = $drafts[0]
            break
        }
        if ($drafts.Count -gt 1) {
            throw "Expected 1 draft release for tag '$Tag', found $($drafts.Count)."
        }
        if ($attempt -lt $DiscoveryRetries) {
            Write-Host "Draft release for '$Tag' not listed yet; retrying ($attempt/$DiscoveryRetries)..."
            Start-Sleep -Seconds $DiscoveryDelaySeconds
        }
    }
    if ($null -eq $draftMatch) {
        throw "Created draft release for tag '$Tag' could not be found via GitHub API."
    }
    $draftId = $draftMatch.Id
    $draftUrl = $draftMatch.HtmlUrl
    Write-Host "Draft release created: id=$draftId url=$draftUrl"

    # 5. Verify EVERY expected asset exists on the draft with state=uploaded and exact size.
    $assetsResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
        'api',
        "repos/$Repository/releases/$draftId/assets?per_page=100"
    )
    if ($assetsResult.ExitCode -ne 0) {
        throw "Failed to list draft release assets for id=$draftId (exit $($assetsResult.ExitCode)): $($assetsResult.CombinedText)"
    }
    $parsedAssets = if ([string]::IsNullOrWhiteSpace($assetsResult.Text)) { $null } else { $assetsResult.Text | ConvertFrom-Json }
    $remoteAssets = if ($null -eq $parsedAssets) { @() } else { @($parsedAssets) }
    if ($remoteAssets.Count -ne $expectedAssets.Count) {
        throw "Uploaded asset count mismatch on draft id=$draftId (expected $($expectedAssets.Count), got $($remoteAssets.Count))."
    }

    foreach ($assetName in $expectedAssets.Keys) {
        $expectedSize = [int64]$expectedAssets[$assetName]
        $matched = @($remoteAssets | Where-Object { $_.name -eq $assetName })
        if ($matched.Count -ne 1) {
            throw "Expected exactly 1 uploaded asset named '$assetName' on draft id=$draftId (found $($matched.Count))."
        }
        $remoteAsset = $matched[0]
        if ($remoteAsset.state -ne 'uploaded') {
            throw "Asset '$assetName' on draft id=$draftId is not in 'uploaded' state (state=$($remoteAsset.state))."
        }
        if ([int64]$remoteAsset.size -ne $expectedSize) {
            throw "Asset '$assetName' size mismatch on draft id=$draftId (expected $expectedSize bytes, got $($remoteAsset.size))."
        }
        Write-Host "  verified: $assetName ($($remoteAsset.size) bytes, $($remoteAsset.state))"
    }

    # 6. Either keep as a verified draft or atomically publish (locking immutably).
    if ($Draft) {
        Write-Host "Draft release verified and left unpublished as requested: $draftUrl"
        if ($env:GITHUB_OUTPUT) {
            "release_id=$draftId" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            "release_url=$draftUrl" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            'draft=true' | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            'published=false' | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
        }
    }
    else {
        $publishPayload = [ordered]@{
            draft       = $false
            prerelease  = [bool]$Prerelease
            make_latest = if ($Prerelease) { 'false' } else { 'true' }
        }
        $patchPayloadPath = [System.IO.Path]::GetTempFileName()
        $payloadJson = ($publishPayload | ConvertTo-Json -Compress)
        [System.IO.File]::WriteAllText($patchPayloadPath, $payloadJson, $utf8NoBom)

        Write-Host "Publishing verified draft release id=$draftId (prerelease=$([bool]$Prerelease), make_latest=$($publishPayload.make_latest))..."
        $pubResult = Invoke-ExternalCommand -Command $GhCommand -Arguments @(
            'api',
            '--method', 'PATCH',
            "repos/$Repository/releases/$draftId",
            '--input', $patchPayloadPath
        )
        if ($pubResult.ExitCode -ne 0) {
            throw "Failed to publish draft release id=$draftId (exit $($pubResult.ExitCode)): $($pubResult.CombinedText)"
        }
        $published = $pubResult.Text | ConvertFrom-Json
        if ($published.draft -ne $false) {
            throw "Release id=$draftId remained a draft after publish request."
        }
        $releasePublished = $true

        $publishedAssets = if ($null -eq $published.assets) { @() } else { @($published.assets) }
        if ($publishedAssets.Count -ne $expectedAssets.Count) {
            throw "Published release id=$draftId asset count mismatch (expected $($expectedAssets.Count), got $($publishedAssets.Count))."
        }
        if ([bool]$published.prerelease -ne [bool]$Prerelease) {
            throw "Published release id=$draftId prerelease flag mismatch (expected $([bool]$Prerelease), got $($published.prerelease))."
        }

        $finalUrl = $published.html_url
        Write-Host "Published release $Tag at $finalUrl ($($publishedAssets.Count) assets, prerelease=$($published.prerelease))."
        if ($env:GITHUB_OUTPUT) {
            "release_id=$($published.id)" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            "release_url=$finalUrl" | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            'draft=false' | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
            'published=true' | Out-File -FilePath $env:GITHUB_OUTPUT -Append -Encoding utf8
        }
    }
}
catch {
    $originalError = $_
    if (-not $releasePublished) {
        Invoke-RollbackCleanup `
            -Repo $Repository `
            -TagName $Tag `
            -DraftReleaseId $draftId `
            -LookupDraft $createAttempted `
            -DeleteTag ([bool]$CleanupTagOnFailure) `
            -GitExe $GitCommand
    }
    throw $originalError
}
finally {
    if ($patchPayloadPath -and (Test-Path -LiteralPath $patchPayloadPath)) {
        Remove-Item -LiteralPath $patchPayloadPath -Force -ErrorAction SilentlyContinue
    }
}
