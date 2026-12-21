# Building

`FNCReborn-Setup.exe` (source in `installer/`, see
[installer/README.md](../installer/README.md)) does everything. From a command
prompt:

```
FNCReborn-Setup --cli --dir C:\FNCReborn --game "D:\Games\Fight Night Champion.iso" --accept-license
```

Each step records its completion in `build/stamps`, so running Setup again
continues where it stopped, and redoes a step only when its inputs changed.

| Step | Output |
|---|---|
| 1. Download the build tools (clang, CMake, Ninja, Microsoft's C++ libraries) | `build/toolchain` |
| 2. Unpack the source carried in Setup (not in a git work folder) | `project`, `config`, `patches`, `tools` |
| 3. Extract your `.iso` or copy your game folder | `dist/game` |
| 4. Download the ReXGlue SDK at the commit in `config/sdk_commit.txt`, apply `patches/rexglue-sdk.patch`, build and install it | `build/rexglue-sdk`, `build/sdk` |
| 5. Recompile `dist/game/default.xex` with `config/fnc_manifest.toml` | `build/generated` |
| 6. Compile the game and copy it with the SDK's DLLs and the default settings | `build/game`, `dist/FNCReborn.exe`, `dist/FNCReborn.toml` |
| 7. Add the DISPLAY tab to the Settings screen | `dist/game/databigs/xenon/fe.big` (original kept as `fe.big.orig`) |
| 8. With Title Update 2 in `dlc/000B0000`: the same again with the update applied | `build/tu2`, `dist/FNCReborn-TU2.exe` |

A log is written to `build/setup.log`.

To start completely from scratch, delete the `build` and `dist` folders. Your
saves are in `Documents\FNCReborn` and are not touched.

The recompiled code is built for the CPU of the PC that builds it: x86-64-v3
(AVX2, FMA3; Intel Haswell / AMD Zen and newer) when available, x86-64-v2
otherwise. To build for a different PC, pass `-DFNC_CPU_LEVEL=v2` or `v3` to the
game's CMake configure step.

## Troubleshooting

**"default.xex is not the version this port was made for"**
The port's hooks refer to fixed addresses in one specific build of the game.
Other versions will most likely not work.

**The SDK download fails**
Check your internet connection and run Setup again. If the problem persists,
delete `build/rexglue-sdk` and retry.

**The build runs out of memory**
Close other programs. Compiling the recompiled code needs a lot of RAM; 16 GB
is the practical minimum.

**Removing the DISPLAY tab**
Copy `fe.big.orig` over `fe.big` in `dist/game/databigs/xenon`.

**The game starts but shows a black screen or crashes**
Make sure your GPU driver is up to date and supports Direct3D 12. If the
problem persists, open an issue and include `build/setup.log`,
`dist/FNCReborn.log` and, after a crash, `dist/FNCReborn_crash.txt`.
