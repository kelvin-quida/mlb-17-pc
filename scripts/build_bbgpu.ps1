# Reproducible build script for bbgpu.dll (GPU-only C-ABI DLL)
# Source is tracked as the third_party/bbgpu_src submodule (kelvin-quida/show24-pc, branch mlb17).
# Requires MSYS2 CLANG64 installed at C:\msys64 (or override via -Msys2Root).
param(
    [string]$Msys2Root = 'C:\msys64',
    [string]$BuildType = 'RelWithDebInfo',
    [ValidateSet('ON', 'OFF')] [string]$Lto = 'ON',
    [ValidateSet('off', 'generate', 'use')] [string]$Pgo = 'off',
    [string]$PgoDir = '',
    [switch]$CleanPgo,
    [switch]$MergePgo,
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
    throw "bbgpu source not found at $SrcGpu. Run 'git submodule update --init --recursive' first."
}

$PgoDirArg = ''
if ($Pgo -ne 'off') {
    if ([string]::IsNullOrWhiteSpace($PgoDir)) {
        $WinPgoDir = Join-Path $RepoRoot 'build\pgo'
    } else {
        $WinPgoDir = $PgoDir
    }
    if (Test-Path $WinPgoDir) {
        $WinPgoDir = (Resolve-Path $WinPgoDir).Path
    }
    # Keep Windows drive format with forward slashes: native Win32 bbgpu.dll writes .profraw via Win32 APIs,
    # and MSYS2 CMake/Clang/llvm-profdata accept D:/... directly.
    $WinPgoDirFwd = $WinPgoDir -replace '\\', '/'
    $ClangBin = Join-Path $Msys2Root 'clang64\bin'
    $ProfDataExe = Join-Path $ClangBin 'llvm-profdata.exe'

    if ($Pgo -eq 'generate') {
        New-Item -ItemType Directory -Force -Path $WinPgoDir | Out-Null
        if ($CleanPgo) {
            Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $WinPgoDir '*.profraw')
            Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $WinPgoDir 'merged.profdata')
            Write-Host "Cleaned existing PGO files in: $WinPgoDir"
        }
    } elseif ($Pgo -eq 'use') {
        if (-not $WinPgoDirFwd.EndsWith('.profdata', [StringComparison]::OrdinalIgnoreCase)) {
            $MergedPath = Join-Path $WinPgoDir 'merged.profdata'
            if ($MergePgo -or -not (Test-Path $MergedPath)) {
                $ProfRawFiles = @(Get-ChildItem -Path $WinPgoDir -Filter '*.profraw' -File -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
                if ($ProfRawFiles.Count -eq 0) {
                    throw "No .profraw files found in '$WinPgoDir'. Run a PGO generate training session first."
                }
                Write-Host "Merging $($ProfRawFiles.Count) .profraw file(s) into $MergedPath..."
                & $ProfDataExe merge -output="$MergedPath" @ProfRawFiles
                if ($LASTEXITCODE -ne 0) {
                    throw "llvm-profdata merge failed (exit $LASTEXITCODE)"
                }
                & $ProfDataExe show --topn=5 "$MergedPath"
            }
        } elseif (-not (Test-Path $WinPgoDir)) {
            throw "PGO profile file not found: '$WinPgoDir'"
        }
    }

    $PgoDirArg = "-DBB_PGO_DIR=`"$WinPgoDirFwd`""
    Write-Host "Building bbgpu.dll: BuildType=$BuildType Lto=$Lto Pgo=$Pgo PgoDir=$WinPgoDirFwd"
} else {
    Write-Host "Building bbgpu.dll: BuildType=$BuildType Lto=$Lto Pgo=$Pgo"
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
if [ -d third_party/bbgpu_src/gpu/patches/fsr-vulkan ] && [ -d third_party/bbgpu_src/gpu/third_party/fsr-vulkan ]; then
    for p in third_party/bbgpu_src/gpu/patches/fsr-vulkan/*.patch; do
        [ -f "`$p" ] || continue
        if git -C third_party/bbgpu_src/gpu/third_party/fsr-vulkan apply --check "$PosixRoot/`$p" 2>/dev/null; then
            git -C third_party/bbgpu_src/gpu/third_party/fsr-vulkan apply "$PosixRoot/`$p"
        fi
    done
fi
cmake -S third_party/bbgpu_src/gpu -B build/bbgpu -G Ninja \
    -DCMAKE_BUILD_TYPE=$BuildType \
    -DBB_PGO=$Pgo -DBB_LTO=$Lto $PgoDirArg -DBB_PREFIX_MAP=OFF \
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

$Fsr4Src = Join-Path $RepoRoot 'third_party\bbgpu_src\fsr4_shaders'
$Fsr4RuntimeDst = Join-Path $RuntimeDir 'fsr4_shaders'
if (Test-Path (Join-Path $Fsr4Src 'rcas.spv')) {
    if (Test-Path $Fsr4RuntimeDst) {
        Remove-Item -Recurse -Force $Fsr4RuntimeDst
    }
    Copy-Item -Recurse -Force $Fsr4Src $Fsr4RuntimeDst
    $Fsr4Count = (Get-ChildItem -Recurse -File $Fsr4RuntimeDst).Count
    Write-Host "Bundled FSR 4 v07 shaders into: $Fsr4RuntimeDst ($Fsr4Count files)"
}

$Fsr4LiteSrc = Join-Path $RepoRoot 'third_party\bbgpu_src\fsr4_lite_shaders'
$Fsr4LiteRuntimeDst = Join-Path $RuntimeDir 'fsr4_lite_shaders'
if (Test-Path (Join-Path $Fsr4LiteSrc 'rcas_412.spv')) {
    if (Test-Path $Fsr4LiteRuntimeDst) {
        Remove-Item -Recurse -Force $Fsr4LiteRuntimeDst
    }
    Copy-Item -Recurse -Force $Fsr4LiteSrc $Fsr4LiteRuntimeDst
    $Fsr4LiteCount = (Get-ChildItem -Recurse -File $Fsr4LiteRuntimeDst).Count
    Write-Host "Bundled FSR 4.1.2 Lite shaders into: $Fsr4LiteRuntimeDst ($Fsr4LiteCount files)"
}

if (-not $SkipCopy) {
    foreach ($Preset in @('windows-diag', 'windows-prod')) {
        $TargetDir = Join-Path $RepoRoot "build\$Preset\bbgpu"
        if (Test-Path (Join-Path $RepoRoot "build\$Preset")) {
            New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
            Copy-Item -Force (Join-Path $RuntimeDir '*.dll') $TargetDir
            if (Test-Path $Fsr4RuntimeDst) {
                $TargetFsr4 = Join-Path $TargetDir 'fsr4_shaders'
                if (Test-Path $TargetFsr4) {
                    Remove-Item -Recurse -Force $TargetFsr4
                }
                Copy-Item -Recurse -Force $Fsr4RuntimeDst $TargetFsr4
            }
            if (Test-Path $Fsr4LiteRuntimeDst) {
                $TargetFsr4Lite = Join-Path $TargetDir 'fsr4_lite_shaders'
                if (Test-Path $TargetFsr4Lite) {
                    Remove-Item -Recurse -Force $TargetFsr4Lite
                }
                Copy-Item -Recurse -Force $Fsr4LiteRuntimeDst $TargetFsr4Lite
            }
            Write-Host "Copied bbgpu runtime to: $TargetDir"
        }
    }
}
