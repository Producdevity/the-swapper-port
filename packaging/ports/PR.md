## Game Information

- **New Port for**: The Swapper
- **URL**: https://store.steampowered.com/app/231160/The_Swapper/

## Authorship & Testing

- [x] I wrote and understand this script/patch myself, or clearly marked which parts came from an AI assistant and reviewed them
- [x] I can explain every non-standard line in my launch script

## Submission Requirements

### CFW Tests

Ensure your game has been tested on all major CFWs:

- [ ] ArkOS
- [ ] AmberELEC
- [x] ROCKNIX (RG40XX-H / H700, Panfrost)
- [x] muOS (RG35XX-H / H700)
- [x] Knulli (RG40XX-H / H700)
- [ ] Crossmix (Optional)
- [x] dArkOS (R36S / RK3326)

### Resolution Tests

Test all major resolutions:

- [ ] 320x240 (Optional)
- [x] 640x480
- [ ] 1024x768
- [ ] 1280x720
- [ ] 720x720

## File Structure

- Your port should have the following structure:
  - portname/
    - port.json
    - README.md
    - screenshot.png
    - cover.png
    - gameinfo.xml
    - Port Name.sh
    - portname/
      - <portfiles here>

## Script Conventions

The launch script follows PortMaster's Mono ports (tasksetter, `libgl_${CFW_NAME}.txt`, `pm_finish`), with these additions:

- **First-launch patcher**: uses `utils/patcher.txt` to build the ASTC texture cache. The game's textures stay unmodified.
- **Texture compression hook** (`libtexture_astc.so` via `LD_PRELOAD`): loads the ASTC textures from the cache on supported drivers. Panfrost on the Mali-G31 advertises ASTC but crashes when it draws such a texture, so the driver compresses the textures to BC3 there. With gl4es on the Mali blob, transparent parts of ASTC textures become opaque, so font and TGA detail textures with much transparency stay uncompressed.
- **FMOD compatibility layer** (`libfmodex.so`): translates FMOD audio calls to SDL_mixer and streams large audio files.
- **Steam shim** (`libsteam_api.so`): reports Steam as unavailable. It does not emulate Steam, bypass ownership checks or decrypt tickets.
- **`MONO_MANAGED_WATCHER=1`**: prevents a crash from infinite recursion in Mono's FileSystemWatcher.

## Additional Resources

For an in-depth guide on creating a pull request, refer to: [PortMaster Game Packaging Guide](https://portmaster.games/packaging.html#creating-a-pull-request)
