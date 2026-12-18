# Development Documentation

## Getting Started

- **[VSCode Setup](./vscode-setup.md)** - IDE configuration, extensions, and auto-deploy
- **[Shader Workflow](./shader-workflow.md)** - Fast shader iteration and deployment
- **[Nsight Perf](./nsight-perf.md)** - GPU hardware counters per render pass (Developer Tools, `NVPERF_SUPPORT`)

## Subsystems

- **[Scene Settings Framework](./scene-settings-framework.md)** - Interior/time-of-day/weather/location setting overrides, the generated catalog, and what the port left out

## Quick Links

### Common Tasks

- **Fast shader deployment:** `cmake --build build/ALL --target COPY_SHADERS`
- **Full build with deployment:** `cmake --preset ALL-WITH-AUTO-DEPLOYMENT` then `cmake --build build/ALL --config Release --target DEPLOY_ALL`
- **Validate shader permutations:** `hlslkit-compile` (see `.claude/CLAUDE.md` "Shader validation")
- **Create a worktree with submodules + local preset:** `pwsh ./tools/new-worktree.ps1 -Name my-branch`
- **Install optional git alias:** `pwsh ./tools/install-worktree-alias.ps1`

### Build Presets

- `ALL` - Standard build (no auto-deployment)
- `ALL-WITH-AUTO-DEPLOYMENT` - Configure only. Copy `CMakeUserPresets.json.template` to `CMakeUserPresets.json` and set `CommunityShadersOutputDir`. `BuildRelease.bat` needs a matching build preset.
- `Dev` - Optimized DLL + AIO folder (`BuildDev.bat`)
- `Dev-Fast` - Fastest iteration: Ninja, /Od, DLL only (`BuildDevFast.bat`)

See `CMakePresets.json` for all available presets.

## Linux Cross-Compile & SDK Helpers

- **Cross-compile & MO2 deploy:** `python3 tools/build_rogue_local.py --deploy "<MO2 Mod Path>"` (pass `--no-deploy` to compile only; `--include-alpha` and `--enable-loopback-server` are OFF by default so shipping builds exclude experimental Alpha features and link zero `WS2_32.dll` imports).
- **AMD FidelityFX SDK 2.x (FSR 3.1 / 4.x + Frame Generation):** `python3 tools/fetch_fsr_sdk.py --dest "<MO2 Mod Path>" --with-framegen` (verify existing install with `--verify`).
- **Intel XeSS:** `python3 tools/fetch_xess_sdk.py --dest "<MO2 Mod Path>"`
- **Microsoft DXC (`dxcompiler.dll` + `dxil.dll`):** `python3 tools/fetch_dxc.py --dest "<MO2 Mod Path>"` (verify existing install with `--verify`).
- **CMake loopback gate:** `ENABLE_LOOPBACK_SERVER` defaults to `OFF` on shipping presets (`ALL`, `ALL-VS2022`, `ALL-DEBUG`, `PR`) and `ON` on `Dev-Fast`.

## Worktrees

Use `tools/new-worktree.ps1` when creating a new worktree for development. The script:

- Creates the worktree under a sibling `<repo>.worktrees/` directory by default
- Reuses an existing local branch or creates a new one from `HEAD`
- Runs `git submodule update --init --recursive` in the new worktree
- Copies `CMakeUserPresets.json` from the main checkout if it exists there
- Does not overwrite an existing `CMakeUserPresets.json` unless `-ForcePresetCopy` is passed

Examples:

- `pwsh ./tools/new-worktree.ps1 -Name reproj_fixes`
- `pwsh ./tools/new-worktree.ps1 -Name shader-debug -StartPoint main`
- `pwsh ./tools/new-worktree.ps1 -Name clean-build -NoSubmodules`

If you want a Git-native command, install the optional repo-local alias:

- `pwsh ./tools/install-worktree-alias.ps1`
- Then use `git new-worktree reproj_fixes`

The alias is installed into local Git config by default, so it does not affect other users unless they opt in.

## Build Targets

| Target            | Builds DLL | Copies Shaders | Use Case               |
| ----------------- | ---------- | -------------- | ---------------------- |
| `COPY_SHADERS`    | ❌         | ✅             | Fast shader iteration  |
| `DEPLOY_ALL`      | ✅         | ✅             | Full deployment (auto) |
| `prepare_shaders` | ❌         | ✅ (AIO only)  | CI shader validation   |

## Contributing

When adding new features or documentation, please keep development docs organized under `docs/development/`.
