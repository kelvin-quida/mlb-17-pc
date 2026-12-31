param(
    [string]$Version = "0.6.0",
    [string]$Preset = "windows-prod",
    [switch]$Build,
    [switch]$IncludeBbGpu = $true,
    [switch]$NoStripBbGpu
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
    $LauncherExe = Join-Path $BuildDir "MLB17Launcher.exe"
    if (Test-Path $LauncherExe) {
        Copy-Item -Force $LauncherExe (Join-Path $StageDir "MLB17Launcher.exe")
        Write-Host "==> Bundled MLB17Launcher.exe"
    }
    $RecompManifest = Join-Path $RepoRoot "recomplauncher.json"
    if (Test-Path $RecompManifest) {
        Copy-Item -Force $RecompManifest (Join-Path $StageDir "recomplauncher.json")
        Write-Host "==> Bundled recomplauncher.json"
    }
    Copy-Item -Force (Join-Path $RepoRoot "LICENSE") (Join-Path $StageDir "LICENSE")
    Copy-Item -Force (Join-Path $RepoRoot "NOTICE.md") (Join-Path $StageDir "NOTICE.md")
    Copy-Item -Force $InstallReadmePath (Join-Path $StageDir "README.md")
    Copy-Item -Force $NotesPath (Join-Path $StageDir "RELEASE_NOTES.md")

    # Bundle the default bbgpu Vulkan renderer runtime DLLs when present.
    if ($IncludeBbGpu) {
        $BbGpuSrcDir = Join-Path $BuildDir "bbgpu"
        if (-not (Test-Path (Join-Path $BbGpuSrcDir "bbgpu.dll"))) {
            $BbGpuSrcDir = Join-Path $RepoRoot "build\bbgpu\runtime"
        }
        if (Test-Path (Join-Path $BbGpuSrcDir "bbgpu.dll")) {
            $BbGpuDstDir = Join-Path $StageDir "bbgpu"
            New-Item -ItemType Directory -Force -Path $BbGpuDstDir | Out-Null
            Copy-Item -Force (Join-Path $BbGpuSrcDir "*.dll") $BbGpuDstDir
            $StagedBbGpu = Join-Path $BbGpuDstDir "bbgpu.dll"
            $StripExe = "C:\msys64\clang64\bin\llvm-strip.exe"
            if (-not $NoStripBbGpu -and (Test-Path $StripExe)) {
                $BeforeMB = [Math]::Round((Get-Item $StagedBbGpu).Length / 1MB, 2)
                & $StripExe --strip-debug $StagedBbGpu
                if ($LASTEXITCODE -ne 0) {
                    throw "llvm-strip --strip-debug failed on $StagedBbGpu (exit $LASTEXITCODE)"
                }
                $AfterMB = [Math]::Round((Get-Item $StagedBbGpu).Length / 1MB, 2)
                Write-Host "==> Bundled bbgpu runtime (stripped debug info: $BeforeMB MiB -> $AfterMB MiB)"
            } else {
                Write-Host "==> Bundled bbgpu runtime from $BbGpuSrcDir"
            }
        } else {
            Write-Warning "bbgpu.dll not found; packaged archive will only include the built-in native renderer."
        }
    }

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
