# The Swapper - Linux ARM Port

A PortMaster port of The Swapper for AArch64 handhelds. It uses the Windows version from
[Steam](https://store.steampowered.com/app/231160/The_Swapper/).

**This repository contains no game data. You need your own copy of the game.**

<img width="4032" height="3024" alt="TheSwapper_Anbernic_RG40XX-H" src="https://github.com/user-attachments/assets/33d81d3d-9d48-46e3-81b9-ffc88783fbfe" />

## Game Data

Copy the contents of the Steam install folder into:

```text
ports/theswapper/gamedata/
```

The folder should contain `TheSwapper.exe`, `mainSettings.ini`, and the `data`
directory.

## Runtime

The game is a .NET Framework 4 program and runs on PortMaster's Mono runtime. The port replaces the
game's Windows-only native libraries with Linux versions. It also loads compressed copies of the textures
from a cache, to use less graphics memory. The game's own textures stay unmodified.

## Layout

- `src/`: native compatibility libraries.
- `packaging/`: PortMaster launcher, setup script, metadata, and seed profile.
- `scripts/`: build and deployment helpers.
- `build/`: generated output.
- `Dockerfile`: AArch64 build environment.

## Build

Build the native libraries in Docker:

```bash
scripts/build-docker.sh
```

`make` builds them without Docker and needs `aarch64-linux-gnu-gcc`. `make package` also creates the package
folder `build/package/ports/theswapper/`.

Install [pre-commit](https://pre-commit.com) and run `pre-commit install` once. It formats and lints each commit;
`pre-commit run --all-files` checks the whole repository.

## Deploy

Build first, then run the script for the firmware on the device:

```bash
scripts/deploy-muos.sh <ssh-host>
scripts/deploy-knulli.sh <ssh-host>
scripts/deploy-rocknix.sh <ssh-host>
scripts/deploy-amberelec.sh <ssh-host>
scripts/deploy-darkos.sh <ssh-host>
```

The dArkOS script needs an AArch64 dArkOS. The muOS script needs ImageMagick.

To test the installation that players use, add `--autoinstall`. This copies the zip to PortMaster's
autoinstall folder. Open PortMaster on the device to install it.

The default folders are those of a device with one SD card. For two cards, set the folders on every
firmware except muOS:

| Firmware | Default for `--ports-dir` | Default for `--autoinstall-dir` |
| -------- | ------------------------- | ------------------------------- |
| Knulli | `/userdata/roms/ports` | `/userdata/system/.local/share/PortMaster/autoinstall` |
| ROCKNIX, AmberELEC | `/storage/roms/ports` | `/storage/roms/ports/PortMaster/autoinstall` |
| dArkOS | `/roms/ports` | `/roms/tools/PortMaster/autoinstall` |

| Variable | Effect |
| -------- | ------ |
| `SWAPPER_DEPLOY_HOST` | Device to use when no `<ssh-host>` is given |
| `SWAPPER_GAMEFILES_DIR` | Steam install folder to copy to `ports/theswapper/gamedata` |
| `SWAPPER_RESET_SETUP=1` | Runs the first-launch setup again on the next launch and rebuilds the texture cache |

## First Launch

PortMaster's patcher runs the setup, which:

1. checks the game files,
2. installs the Mono DLL map,
3. builds the compressed texture cache,
4. adds a profile if there is none. It turns off the improved graphics settings, to use less memory on
   devices with 1 GB of RAM.
