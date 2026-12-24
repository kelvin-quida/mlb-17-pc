param(
    [string]$Version = "0.1.0",
    [string]$Preset = "windows-prod",
    [switch]$Build
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $RepoRoot
try {
    $BuildDir = Join-Path $RepoRoot "build\$Preset"
    $ReqFiles = @("mlb17-run.exe", "mlb17-inspect.exe", "SDL3.dll")

    $Missing = $false
    foreach ($f in $ReqFiles) {
        if (-not (Test-Path (Join-Path $BuildDir $f))) {
            $Missing = $true
            break
        }
    }

    if ($Build -or $Missing) {
        Write-Host "==> Building preset '$Preset'..."
        cmake --build --preset $Preset
        if ($LASTEXITCODE -ne 0) {
            throw "cmake --build --preset $Preset failed with exit code $LASTEXITCODE"
        }
    }

    $NotesPath = Join-Path $RepoRoot "docs\RELEASE_NOTES_v$Version.md"
    if (-not (Test-Path $NotesPath)) {
        throw "Release notes not found: $NotesPath"
    }

    $InstallReadmePath = Join-Path $RepoRoot "docs\INSTALL_README.md"
    if (-not (Test-Path $InstallReadmePath)) {
        throw "Dist install guide not found: $InstallReadmePath"
    }

    $DistRoot = Join-Path $RepoRoot "dist"
    $PkgName = "mlb17-pc-v$Version-win64"
    $StageDir = Join-Path $DistRoot $PkgName
    $ZipPath = Join-Path $DistRoot "$PkgName.zip"
    $SumsPath = Join-Path $DistRoot "SHA256SUMS.txt"

    if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
    if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
    New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

    foreach ($f in $ReqFiles) {
        Copy-Item -Force (Join-Path $BuildDir $f) (Join-Path $StageDir $f)
    }
    Copy-Item -Force (Join-Path $RepoRoot "LICENSE") (Join-Path $StageDir "LICENSE")
    Copy-Item -Force (Join-Path $RepoRoot "NOTICE.md") (Join-Path $StageDir "NOTICE.md")
    Copy-Item -Force $InstallReadmePath (Join-Path $StageDir "README.md")
    Copy-Item -Force $NotesPath (Join-Path $StageDir "RELEASE_NOTES.md")

    Write-Host "==> Smoke-testing staged mlb17-run.exe (expects exit code 2)..."
    $StagedExe = Join-Path $StageDir "mlb17-run.exe"
    $prevErrPref = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $usageOut = & $StagedExe 2>&1
    $smokeCode = $LASTEXITCODE
    $ErrorActionPreference = $prevErrPref
    if ($smokeCode -ne 2) {
        throw "Smoke test failed: expected exit code 2, got $smokeCode. Output: $usageOut"
    }
    $global:LASTEXITCODE = 0

    Write-Host "==> Creating archive $ZipPath..."
    Compress-Archive -Path $StageDir -DestinationPath $ZipPath -Force

    $Hash = (Get-FileHash -Algorithm SHA256 -Path $ZipPath).Hash.ToLowerInvariant()
    $SumLine = "$Hash  $PkgName.zip"
    [System.IO.File]::WriteAllText($SumsPath, "$SumLine`n", [System.Text.UTF8Encoding]::new($false))

    $ZipSizeMB = [Math]::Round((Get-Item $ZipPath).Length / 1MB, 2)
    Write-Host "==> Packaged successfully!"
    Write-Host "    Archive : $ZipPath ($ZipSizeMB MiB)"
    Write-Host "    SHA256  : $SumLine"
} finally {
    Pop-Location
}
