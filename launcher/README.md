# MLB 17 PC Launcher

A standalone Win32/GDI+ GUI launcher for `mlb17-run.exe` (*MLB The Show 17*, `CUSA06387`). It does not link against the runtime or bundle any proprietary game files.

## Building

### Integrated with the main CMake presets

```powershell
cmake --preset windows-prod
cmake --build --preset windows-prod --target MLB17Launcher
```

This outputs `build\windows-prod\MLB17Launcher.exe` right next to `mlb17-run.exe`. Pass `-DMLB17_BUILD_LAUNCHER=OFF` to disable building the launcher.

### Standalone

```powershell
cmake -S launcher -B build/launcher -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_LINKER=lld-link -DCMAKE_BUILD_TYPE=Release
cmake --build build/launcher
```

Place `MLB17Launcher.exe` next to `mlb17-run.exe` (it also automatically finds `build\windows-prod\mlb17-run.exe` or `build\windows-diag\mlb17-run.exe` when launched from a source checkout).

## What the launcher checks

- `mlb17-run.exe` and `SDL3.dll` (required)
- `bbgpu\bbgpu.dll` (optional; falls back to the built-in `native` VideoCore renderer if missing)
- Extracted *MLB The Show 17* game folder (`CUSA06387`):
  - `eboot.bin` (must have a valid PS4 FSELF or ELF header)
  - `sce_sys\param.sfo` (checked for `CUSA06387`; warns if omitted)
  - `sce_module\libc.prx`, `sce_module\libSceFios2.prx`, `PS4\ffmpeg.prx`

## Hero artwork

If `launcher/assets/background.jpg` is present at build time, it is embedded into `MLB17Launcher.exe` as `RCDATA 101` and used as the Play tab background. At runtime, the launcher searches in order:

1. External override next to `MLB17Launcher.exe`: `assets\background.jpg` or `assets\background.png`
2. Embedded resource (`RCDATA 101`, built from `launcher/assets/background.jpg`)
3. Game dump artwork (`sce_sys\pic0.png` or `sce_sys\pic1.png`)
4. Built-in stadium-night gradient fallback

## Settings passed to `mlb17-run.exe`

| Setting | Mechanism |
| --- | --- |
| VSync | `BB_PRESENT_MODE=Immediate` when Off (default Mailbox) |
| Unlock FPS | `--unlock-fps` (gameplay unlocked on 8192 Hz dt grid; menus/FMV stay at 60 FPS) |
| Fullscreen | `BB_FULLSCREEN=1` or `0` |
| Resolution | `BB_OUTPUT_RES=WxH` and `BB_WINDOW_SIZE=WxH` (`1280x720`, `1920x1080`, `2560x1440`, `3840x2160`) |
| Upscaler | `BB_UPSCALER=off|fsr3|fsr4|fsr4_lite|fsr1|taa` (unset for `Auto`, respecting in-game `bbport.ini`; `FSR 4` and `FSR 4 Lite` pills stay disabled until shaders are installed. Download them directly inside **Settings → FSR 4 Neural Upscalers** — stored persistently in `%APPDATA%\MLB17Launcher\` so they survive updates — or place them inside `bbgpu\` / `mlb17_userdata\`) |
| Quality | `BB_UPSCALE_PRESET=0..4` (Native AA, Quality, Balanced, Performance, Ultra Performance; passed when `FSR 3.1`, `FSR 4`, `FSR 4 Lite`, or `FSR 1` is selected) |
| PS4 Pro | `Auto | Off | On` → `BB_NEO_MODE=1` or `0` (`Auto` enables PS4 Pro only for native 1440p/4K with Upscaler `Off`; upscaled modes run on PS4 Base 1080p for automatic HDR upscale + native high-res UI) |
| PS4 Pro display lock | `BB_NEO_DISPLAY_HEIGHT=1080|1440|2160` (automatically emitted when PS4 Pro is active to lock `eboot.bin`'s internal display mode to the selected resolution) |
| User data | `--user-dir <repo>\mlb17_userdata` in a source checkout, or `<runtime_dir>\mlb17_userdata` standalone |

Launcher settings live in `%APPDATA%\MLB17Launcher\launcher.ini`; the last game's console output is captured in `%APPDATA%\MLB17Launcher\last_run.log`.

## Headless FSR 4 Installer CLI (RecompLauncher `prepare`)

`MLB17Launcher.exe` also exposes a windowless CLI mode used by RecompLauncher's `prepare` step (requires no Python or Vulkan SDK):

```powershell
MLB17Launcher.exe --prepare --out-dir "<target_dir>" [--install-fsr4-lite] [--install-fsr4] [--force]
```

- `--install-fsr4-lite`: downloads AMD FidelityFX SDK v2.4.0 `amd_fidelityfx_upscaler_vk.dll`, verifies SHA-256, decompresses/patches the SPIR-V shaders (including the AMD Windows `post` scratch-spill fix), and writes them to `<out-dir>\fsr4_lite_shaders\`.
- `--install-fsr4`: downloads the FSR 4 (v07) INT8 shader pack from `FireBurn/Q2RTX`, applies the `pass11` scratch-spill fix, and writes them to `<out-dir>\fsr4_shaders\`.
- Emits `progress <0..1> <status>` lines to stdout and writes `<out-dir>\fsr4_setup.done` when `--prepare` succeeds.
