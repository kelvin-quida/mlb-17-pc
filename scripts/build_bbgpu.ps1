# Reproducible build script for ChronoRixun/show24-pc bbgpu.dll (GPU-only C-ABI DLL)
# Tested against show24-local commit: 3ee2c12decc7e6c538e48597e7f70c21694c8b5b
# Requires MSYS2 CLANG64 installed at C:\msys64 (or override via -Msys2Root).
param(
    [string]$Msys2Root = 'C:\msys64',
    [string]$BuildType = 'RelWithDebInfo',
    [switch]$SkipCopy
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$SrcGpu   = Join-Path $RepoRoot 'third_party\bbgpu_src\gpu'
$BuildDir = Join-Path $RepoRoot 'build\bbgpu'
$RuntimeDir = Join-Path $BuildDir 'runtime'
$BashExe  = Join-Path $Msys2Root 'usr\bin\bash.exe'

if (-not (Test-Path $BashExe)) {
    throw "MSYS2 bash not found at $BashExe. Install MSYS2: winget install MSYS2.MSYS2"
}
if (-not (Test-Path (Join-Path $SrcGpu 'CMakeLists.txt'))) {
    throw "bbgpu source not found at $SrcGpu. Clone ChronoRixun/show24-pc (show24-local) into third_party\bbgpu_src first."
}

$Drive = $RepoRoot.Substring(0, 1).ToLower()
$PosixRoot = '/' + $Drive + ($RepoRoot.Substring(2) -replace '\\', '/')
$TempSh = Join-Path $env:TEMP 'mlb17_build_bbgpu.sh'
$BuildScript = @"
#!/usr/bin/env bash
set -euo pipefail
export MSYSTEM=CLANG64
export PATH="/clang64/bin:/usr/bin:/bin"
cd "$PosixRoot"
cmake -S third_party/bbgpu_src/gpu -B build/bbgpu -G Ninja \
    -DCMAKE_BUILD_TYPE=$BuildType \
    -DBB_PGO=off -DBB_LTO=OFF -DBB_PREFIX_MAP=OFF \
    -DBBGPU_BUILD_DLL=ON -DBBGPU_GPU_ONLY=ON \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
ninja -C build/bbgpu bbgpu
"@ -replace "`r`n", "`n"
[System.IO.File]::WriteAllText($TempSh, $BuildScript, (New-Object System.Text.UTF8Encoding($false)))
$ShDrive = $TempSh.Substring(0, 1).ToLower()
$PosixSh = '/' + $ShDrive + ($TempSh.Substring(2) -replace '\\', '/')

& $BashExe $PosixSh
$BuildRc = $LASTEXITCODE
Remove-Item -Force -ErrorAction SilentlyContinue $TempSh
if ($BuildRc -ne 0) {
    throw "bbgpu.dll build failed (exit $BuildRc)"
}

$DllPath = Join-Path $BuildDir 'libbbgpu.dll'
if (-not (Test-Path $DllPath)) {
    $DllPath = Join-Path $BuildDir 'bbgpu.dll'
}
if (-not (Test-Path $DllPath)) {
    throw "Expected bbgpu DLL not found in $BuildDir"
}

New-Item -ItemType Directory -Force -Path $RuntimeDir | Out-Null
$DestDll = Join-Path $RuntimeDir 'bbgpu.dll'
Copy-Item -Force $DllPath $DestDll

# Recursively collect dependent MSYS2 CLANG64 DLLs (avoid colliding with host Vulkan SDK DLLs)
$ClangBin = Join-Path $Msys2Root 'clang64\bin'
$Objdump  = Join-Path $ClangBin 'llvm-objdump.exe'
$Queue = New-Object System.Collections.Generic.Queue[string]
$Visited = New-Object System.Collections.Generic.HashSet[string]([StringComparer]::OrdinalIgnoreCase)
$Queue.Enqueue($DestDll)
[void]$Visited.Add((Split-Path -Leaf $DestDll))

while ($Queue.Count -gt 0) {
    $Cur = $Queue.Dequeue()
    $Lines = & $Objdump -p $Cur 2>$null | Select-String 'DLL Name:'
    foreach ($L in $Lines) {
        if ($L.Line -match 'DLL Name:\s+(\S+)') {
            $Name = $Matches[1]
            if ($Visited.Contains($Name)) { continue }
            $Cand = Join-Path $ClangBin $Name
            if (Test-Path $Cand) {
                [void]$Visited.Add($Name)
                $Out = Join-Path $RuntimeDir $Name
                Copy-Item -Force $Cand $Out
                $Queue.Enqueue($Out)
            }
        }
    }
}

Write-Host "Collected bbgpu runtime into: $RuntimeDir ($((Get-ChildItem $RuntimeDir -Filter *.dll).Count) DLLs)"

if (-not $SkipCopy) {
    foreach ($Preset in @('windows-diag', 'windows-prod')) {
        $TargetDir = Join-Path $RepoRoot "build\$Preset\bbgpu"
        if (Test-Path (Join-Path $RepoRoot "build\$Preset")) {
            New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
            Copy-Item -Force (Join-Path $RuntimeDir '*.dll') $TargetDir
            Write-Host "Copied bbgpu runtime to: $TargetDir"
        }
    }
}
