# The Swapper - Linux ARM Port

The Swapper ported to PortMaster-compatible devices and CFWs.
This is for the Windows [Steam release of The Swapper](https://store.steampowered.com/app/231160/The_Swapper/).

**This repository does not contain game data. Users must provide their own
legally owned copy of the game.**

<img width="4032" height="3024" alt="TheSwapper_Anbernic_RG40XX-H" src="https://github.com/user-attachments/assets/33d81d3d-9d48-46e3-81b9-ffc88783fbfe" />

## Game Data

Copy the contents of the Steam install folder into:

```text
ports/theswapper/gamedata/
```

The folder should contain `TheSwapper.exe`, `mainSettings.ini`, and the `data`
directory.

## Runtime

The game is a .NET Framework 4 assembly. The port runs it through PortMaster's
Mono runtime and supplies native Linux replacements for the Windows-only native
libraries used by the game. A runtime texture hook uses a compressed cache to
reduce graphics memory use without modifying the game assets.

## Layout

- `src/`: native compatibility libraries.
- `packaging/`: PortMaster launcher, setup script, metadata, and seed profile.
- `scripts/`: build and deployment helpers.
- `build/`: generated output.
- `Dockerfile`: AArch64 build environment.

## Build

Build the native compatibility libraries:

```bash
make
```

Or build in Docker:

```bash
scripts/build-docker.sh
```

Build a PortMaster staging tree:

```bash
make package
```

The package template includes the PortMaster support libraries required by this
port. The build step adds the local compatibility shims into `libs.aarch64`.

## Deploy

After building, deploy the package over SSH:

```bash
scripts/deploy-muos.sh <ssh-host>
```

Deploy to a Knulli device:

```bash
scripts/deploy-knulli.sh <ssh-host>
```

Deploy to a ROCKNIX device:

```bash
scripts/deploy-rocknix.sh <ssh-host>
```

Deploy to an AmberELEC device:

```bash
scripts/deploy-amberelec.sh <ssh-host>
```

Deploy to an AArch64 dArkOS device:

```bash
scripts/deploy-darkos.sh <ssh-host>
```

To test the same install path users will use, copy the zip into PortMaster's
autoinstall folder:

```bash
scripts/deploy-muos.sh --autoinstall <ssh-host>
scripts/deploy-knulli.sh --autoinstall <ssh-host>
scripts/deploy-rocknix.sh --autoinstall <ssh-host>
scripts/deploy-amberelec.sh --autoinstall <ssh-host>
scripts/deploy-darkos.sh --autoinstall <ssh-host>
```

Then open PortMaster on the device. PortMaster will install the zip and update
the frontend metadata.

The deploy scripts use the standard single-card PortMaster paths by default.
The Knulli, ROCKNIX, AmberELEC, and dArkOS helpers also accept explicit directories for a two-SD-card setup:

```bash
scripts/deploy-knulli.sh --ports-dir /userdata/roms/ports <ssh-host>
scripts/deploy-knulli.sh --autoinstall-dir /userdata/system/.local/share/PortMaster/autoinstall <ssh-host>
scripts/deploy-rocknix.sh --ports-dir /storage/roms/ports <ssh-host>
scripts/deploy-rocknix.sh --autoinstall-dir /storage/roms/ports/PortMaster/autoinstall <ssh-host>
scripts/deploy-amberelec.sh --ports-dir /storage/roms/ports <ssh-host>
scripts/deploy-amberelec.sh --autoinstall-dir /storage/roms/ports/PortMaster/autoinstall <ssh-host>
scripts/deploy-darkos.sh --ports-dir /roms/ports <ssh-host>
scripts/deploy-darkos.sh --autoinstall-dir /roms/tools/PortMaster/autoinstall <ssh-host>
```

The host can also be provided with `SWAPPER_DEPLOY_HOST`.

For local testing, `SWAPPER_GAMEFILES_DIR` can point at a Steam install folder
to copy unmodified game files into `ports/theswapper/gamedata`.

```bash
SWAPPER_GAMEFILES_DIR=/path/to/The\ Swapper \
scripts/deploy-muos.sh <ssh-host>
```

Set `SWAPPER_RESET_SETUP=1` to force the first-launch setup step to run again on
the next launch and rebuild the compressed texture cache.

## First Launch

The launcher uses PortMaster's patcher UI for first-run setup. The setup step
validates the game files, installs the Mono DLL map, builds the compressed
texture cache, seeds a low-spec profile if no profile exists yet, and marks
setup complete. The seeded profile disables the improved graphics settings to
reduce memory use on 1 GB devices.

## macOS (64-bit)

The Steam macOS depot cannot run on any current Mac: it ships a 32-bit i386
`TheSwapper.bin.osx`, and macOS dropped 32-bit execution with Catalina. Rosetta 2
only translates x86_64, and no Steam branch (public, `beta2025`, `legacy`)
carries a 64-bit Mac build, so there is nothing to verify or switch to.

`TheSwapper.exe` however is a portable .NET Framework 4 assembly, so the macOS
build reuses the same approach as the Linux port with a different host: run the
depot's own game code under a 64-bit Mono and replace the Windows-only native
libraries.

| Windows library | macOS provider |
|---|---|
| `SDL2.dll`, `SDL2_image.dll` | Homebrew SDL2, or the depot's `osx/` slices under Rosetta |
| `fmodex` | `libfmodex.dylib` shim over SDL2_mixer, or the depot's real FMOD slice under Rosetta |
| `steam_api`, `sdkencryptedappticket` | `src/steam_stub.c` (reports Steam unavailable, no emulation); the FNA-style `CSteamworks` imports the game actually calls stay unfulfilled |
| `kernel32`, `dwmapi` | `src/windows_stub.c` |
| `opengl32.dll` | `OpenGL.framework`, through the rendered DLL map |
| `openal32.dll`, `alut.dll` | `OpenAL.framework` |

### Requirements

```bash
brew install mono sdl2_image sdl2_mixer   # SDL2 itself comes from sdl2 or sdl2-compat
```

### Build

```bash
make macos
```

This produces `build/macos/The Swapper (macOS).app` with the compatibility
dylibs in `Contents/Resources/libs`. Only arm64 is built by default; for a
universal bundle use `make macos MACOS_ARCHS="arm64 x86_64"`.

### Game data

The macOS depot's game files work as a source, since only its launcher is
32-bit. The sync script finds the Steam install, or takes any folder that holds
`TheSwapper.exe` (the Windows depot from `download_depot 231160 231161` works
too), and clones the data into the app bundle:

```bash
scripts/macos-sync-gamedata.sh
scripts/macos-sync-gamedata.sh --target ~/Games/Swapper "$HOME/Downloads/depot_231161"
```

### Run

```bash
open "build/macos/The Swapper (macOS).app"
```

Set `SWAPPER_GAMEDATA` to run against game files elsewhere, `SWAPPER_MONO` to
pick a specific Mono, and `SWAPPER_TRACE_NATIVE=1` to log native calls. Launcher
output goes to `Contents/Resources/log.txt`.

### Notes

- Mono applies an app-config `<dllmap>` only to the entry assembly, so the launcher renders the same DLL map next to every assembly that P/Invokes a Windows library (`SDL2#.dll`, `MiniTK.dll`, `TrueEngine.dll`, ...). Without that, the first `SDL2.dll` lookup from `SDL2#.dll` fails with `DllNotFoundException`.
- The sync step deliberately skips the depot's bundled Mono 4.0 BCL (`mscorlib.dll`, `System*.dll`, `Mono.Posix.dll`, `Mono.Security.dll`, `mono/`). Those 2014 assemblies abort a 64-bit Mono during runtime init, and `MONO_PATH` is left unset for the same reason.
- Saves, profiles and the engine log live in `~/Library/Application Support/Facepalm Games/The Swapper 1000/` (`TrueEngineLog.txt` is the useful one when triaging).
- Steam is unavailable on the Apple silicon path: the depot's `CSteamworks.bundle` is a 32-bit binary and the game's `Steamworks.NET` calls the FNA-style `CSteamworks` entry points, not `steam_api`. Steam init fails, is logged, and the game continues. No achievements or cloud saves, same as the Linux port.
- The ASTC texture cache hook is Linux-only; macOS has no equivalent 1 GB VRAM constraint.
- On an x86_64 host (Rosetta) the launcher prefers the depot's own `osx/` SDL2 and real FMOD slices, the closest match to the original Mac build.
- Verified end to end on macOS 27.0.1 / M1 Pro with Mono 6.14.1 (arm64): the intro level loads and renders, audio goes through the FMOD shim over SDL2_mixer, and quit is clean.
