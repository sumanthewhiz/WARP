<#
.SYNOPSIS
    Downloads and verifies the Qwen3.5 models and the llama.cpp runtime WARP is built with.

.DESCRIPTION
    Reads scripts/models.lock.json and, for every entry selected:
      * models   - downloads each file from https://huggingface.co/<repo>/resolve/<revision>/<path>
                   (an immutable commit URL) into <dest>;
      * runtimes - downloads the llama.cpp release zip and extracts only the listed DLLs (and the
                   OpenMP license) into <dest>.
    Every download is verified against the pinned size and SHA-256; a mismatch, a missing pin or a
    non-commit revision fails. Files that are already present and verify are not downloaded again.
    -CacheDir keeps verified downloads in a shared folder (CI caches it between runs).
    -UpdateLock records the size and SHA-256 of what was downloaded (use after changing a revision
    or URL, review the diff, then commit the lock file).

.EXAMPLE
    pwsh scripts/fetch_models.ps1                                   # everything
    pwsh scripts/fetch_models.ps1 -Only qwen3.5-0.8b,llama.cpp-x64  # a subset
    pwsh scripts/fetch_models.ps1 -Platform ARM64                   # all models + the ARM64 runtime
#>
[CmdletBinding()]
param(
    [string]$LockFile = (Join-Path $PSScriptRoot 'models.lock.json'),
    [string]$Root = (Split-Path -Parent $PSScriptRoot),
    [string[]]$Only = @(),
    [ValidateSet('all', 'ARM64', 'x64')]
    [string]$Platform = 'all',
    [string]$CacheDir = '',
    [switch]$UpdateLock
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$headers = @{ 'User-Agent' = 'warp-build (github.com/sumanthewhiz/WARP)' }

# -Only a,b and -Only a -Only b both work.
$Only = @($Only | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })

function Invoke-WithRetry([scriptblock]$Action, [string]$What) {
    for ($attempt = 1; ; $attempt++) {
        try { return & $Action }
        catch {
            if ($attempt -ge 4) { throw "$What failed after $attempt attempts: $_" }
            Write-Host "  retry $attempt for $What ($($_.Exception.Message))"
            Start-Sleep -Seconds (5 * $attempt)
        }
    }
}

function Get-Sha256([string]$Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant() }

function Get-Prop($Object, [string]$Name) {
    if ($null -eq $Object) { return $null }
    $p = $Object.PSObject.Properties[$Name]
    if ($null -eq $p) { return $null }
    return $p.Value
}

# True when $Path exists with the pinned size and SHA-256 (size first: cheap).
function Test-Pinned([string]$Path, $Size, [string]$Sha256) {
    if (-not $Sha256 -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    if ($Size -and (Get-Item -LiteralPath $Path).Length -ne [int64]$Size) { return $false }
    return (Get-Sha256 $Path) -eq $Sha256.ToLowerInvariant()
}

# Downloads $Uri to $Out (via the cache when -CacheDir is set) and verifies it. Returns the actual
# size and SHA-256. $Entry gets them written back with -UpdateLock.
function Get-VerifiedFile([string]$Uri, [string]$Out, $Entry, [string]$Label) {
    $size = Get-Prop $Entry 'size'
    $sha = [string](Get-Prop $Entry 'sha256')
    if (-not $UpdateLock -and -not $sha) { throw "$Label has no pinned sha256 in the lock file (run with -UpdateLock to record it)" }
    if (Test-Pinned $Out $size $sha) {
        Write-Host ("  {0,-34} up to date" -f $Label)
        return
    }
    New-Item -ItemType Directory -Path (Split-Path -Parent $Out) -Force | Out-Null   # both from the cache and downloaded
    $cached = $null
    if ($CacheDir -and $sha) {
        New-Item -ItemType Directory -Path $CacheDir -Force | Out-Null
        $cached = Join-Path $CacheDir $sha
        if (Test-Pinned $cached $size $sha) {
            Copy-Item -LiteralPath $cached -Destination $Out -Force
            Write-Host ("  {0,-34} from cache" -f $Label)
            return
        }
    }
    $tmp = "$Out.download"
    Invoke-WithRetry { Invoke-WebRequest -Uri $Uri -OutFile $tmp -Headers $headers -TimeoutSec 3600 | Out-Null } "download of $Label" | Out-Null
    $actualSize = (Get-Item -LiteralPath $tmp).Length
    $actualSha = Get-Sha256 $tmp
    if ($UpdateLock) {
        $Entry | Add-Member -NotePropertyName 'size' -NotePropertyValue $actualSize -Force
        $Entry | Add-Member -NotePropertyName 'sha256' -NotePropertyValue $actualSha -Force
    }
    elseif (($size -and $actualSize -ne [int64]$size) -or $actualSha -ne $sha.ToLowerInvariant()) {
        Remove-Item -LiteralPath $tmp -Force
        throw "$Label does not match the lock file (size $actualSize, sha256 $actualSha; expected size $size, sha256 $sha)"
    }
    Move-Item -LiteralPath $tmp -Destination $Out -Force
    if ($CacheDir) {
        New-Item -ItemType Directory -Path $CacheDir -Force | Out-Null
        Copy-Item -LiteralPath $Out -Destination (Join-Path $CacheDir $actualSha) -Force
    }
    Write-Host ("  {0,-34} {1,14:N0} bytes  sha256 {2}" -f $Label, $actualSize, $actualSha)
}

$lock = Get-Content -LiteralPath $LockFile -Raw | ConvertFrom-Json
$selected = 0

foreach ($m in @(Get-Prop $lock 'models')) {
    if ($Only.Count -gt 0 -and $Only -notcontains $m.name) { continue }
    if ($m.revision -notmatch '^[0-9a-f]{40}$') { throw "$($m.name): 'revision' must be a 40-hex commit id, not '$($m.revision)'" }
    $selected++
    Write-Host "$($m.name): $($m.repo)@$($m.revision) ($($m.license))"
    $destDir = Join-Path $Root $m.dest
    foreach ($f in $m.files) {
        $uri = "https://huggingface.co/$($m.repo)/resolve/$($m.revision)/$($f.path)"
        Get-VerifiedFile $uri (Join-Path $destDir $f.dest) $f "$($m.name)/$($f.dest)"
    }
}

foreach ($r in @(Get-Prop $lock 'runtimes')) {
    if ($Only.Count -gt 0 -and $Only -notcontains $r.name) { continue }
    if ($Only.Count -eq 0 -and $Platform -ne 'all' -and $r.platform -ne $Platform) { continue }
    $selected++
    Write-Host "$($r.name): $($r.url)"
    $destDir = Join-Path $Root $r.dest
    $zipDir = if ($CacheDir) { $CacheDir } else { Join-Path $Root 'runtime/.download' }
    $zip = Join-Path $zipDir ([System.IO.Path]::GetFileName(([Uri]$r.url).AbsolutePath))
    Get-VerifiedFile $r.url $zip $r "$($r.name) zip"
    New-Item -ItemType Directory -Path $destDir -Force | Out-Null
    $archive = [System.IO.Compression.ZipFile]::OpenRead($zip)
    try {
        $extracted = 0
        foreach ($pattern in $r.extract) {
            $entries = @($archive.Entries | Where-Object { $_.FullName -notmatch '[\\/]' -and $_.Name -like $pattern })
            if ($entries.Count -eq 0) { throw "$($r.name): the zip has no file matching '$pattern'" }
            foreach ($e in $entries) {
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e, (Join-Path $destDir $e.Name), $true)
                $extracted++
            }
        }
        Write-Host ("  extracted {0} files into {1}" -f $extracted, $r.dest)
    }
    finally { $archive.Dispose() }
}

if ($selected -eq 0) { throw "nothing selected (check -Only / -Platform against the names in $LockFile)" }
if ($UpdateLock) {
    $lock | ConvertTo-Json -Depth 32 | Set-Content -LiteralPath $LockFile -Encoding utf8
    Write-Host "Recorded sizes and SHA-256 values in $LockFile - review the diff before committing."
}
