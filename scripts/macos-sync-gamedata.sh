#!/bin/bash
# Copy The Swapper game files into the macOS app bundle (or any target folder).
#
# Uses an APFS clone when the filesystem allows it, so a ~1 GB game data tree
# costs no extra disk space. The Steam macOS depot works as a source: the depot's
# TheSwapper.exe and data/ are platform independent, only its launcher is 32-bit.

set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd -P)"
DEFAULT_TARGET="$REPO_DIR/build/macos/The Swapper (macOS).app/Contents/Resources/gamedata"

TARGET="${SWAPPER_MACOS_TARGET:-$DEFAULT_TARGET}"
SOURCE="${SWAPPER_GAMEFILES_DIR:-}"

usage() {
  cat <<'EOF'
usage: macos-sync-gamedata.sh [OPTIONS] [SOURCE]

Copies The Swapper game files into the macOS port's gamedata folder.

  SOURCE                 Steam install folder (the one holding TheSwapper.exe).
                         Defaults to $SWAPPER_GAMEFILES_DIR, then to the first
                         Steam library that has The Swapper installed.
  --target DIR           Destination. Defaults to the built app bundle's
                         Contents/Resources/gamedata (or $SWAPPER_MACOS_TARGET).
  -h, --help             Show this help.

Examples:
  scripts/macos-sync-gamedata.sh
  scripts/macos-sync-gamedata.sh "/Users/me/Downloads/depot_231161"
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --target)
      [ "$#" -ge 2 ] || { usage >&2; exit 2; }
      TARGET="$2"
      shift 2
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    -*)
      echo "unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      SOURCE="$1"
      shift
      ;;
  esac
done

steam_libraries() {
  local vdf="$HOME/Library/Application Support/Steam/steamapps/libraryfolders.vdf"
  if [ -f "$vdf" ]; then
    sed -n 's/.*"path"[[:space:]]*"\(.*\)".*/\1/p' "$vdf"
  fi
  printf '%s\n' "$HOME/Library/Application Support/Steam"
}

find_steam_source() {
  local library candidate
  while IFS= read -r library; do
    [ -n "$library" ] || continue
    candidate="$library/steamapps/common/The Swapper/The Swapper.app/Contents/Resources"
    if [ -f "$candidate/TheSwapper.exe" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
    candidate="$library/steamapps/common/The Swapper"
    if [ -f "$candidate/TheSwapper.exe" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done < <(steam_libraries)

  return 1
}

if [ -z "$SOURCE" ]; then
  SOURCE="$(find_steam_source || true)"
  if [ -z "$SOURCE" ]; then
    echo "Could not find a Steam install of The Swapper." >&2
    echo "Pass the folder that contains TheSwapper.exe, or set SWAPPER_GAMEFILES_DIR." >&2
    exit 1
  fi
fi

[ -f "$SOURCE/TheSwapper.exe" ] || {
  echo "No TheSwapper.exe in $SOURCE" >&2
  exit 1
}
[ -d "$SOURCE/data" ] || {
  echo "No data directory in $SOURCE; copy the full Steam install." >&2
  exit 1
}

# Everything below deletes inside TARGET, so resolve both paths and refuse
# overlapping trees: "--target <source>" would otherwise delete the game.
SOURCE="$(cd "$SOURCE" && pwd -P)" || exit 1
mkdir -p "$TARGET" || exit 1
TARGET="$(cd "$TARGET" && pwd -P)" || exit 1
case "$TARGET/" in
  "$SOURCE/"*)
    echo "refusing to sync: target is inside the source ($TARGET)" >&2
    exit 1
    ;;
esac
case "$SOURCE/" in
  "$TARGET/"*)
    echo "refusing to sync: source is inside the target ($SOURCE)" >&2
    exit 1
    ;;
esac
[ "$SOURCE" != "$TARGET" ] || {
  echo "refusing to sync: source and target are the same directory" >&2
  exit 1
}

copy_entry() {
  local name="$1"
  if [ ! -e "$SOURCE/$name" ]; then
    # The source is authoritative: a re-sync from a different depot must not
    # leave stale copies (e.g. osx/ from the macOS depot) behind.
    rm -rf "${TARGET:?}/$name"
    return 0
  fi
  rm -rf "${TARGET:?}/$name"
  # cp -c clones on APFS; fall back to a plain copy elsewhere.
  cp -cR "$SOURCE/$name" "$TARGET/$name" 2>/dev/null || cp -R "$SOURCE/$name" "$TARGET/$name"
}

# The Steam macOS depot ships the Mono 4.0 BCL the original 32-bit launcher used.
# Those assemblies must not travel with the game: a 64-bit Mono would load the
# 2014 mscorlib and abort during runtime init.
is_runtime_owned() {
  case "$1" in
    mscorlib.dll | System.dll | System.*.dll | Mono.Posix.dll | Mono.Security.dll | config.xml | TheSwapper.bin.osx | mono) return 0 ;;
  esac
  return 1
}

for stale in mscorlib.dll System.dll System.*.dll Mono.Posix.dll Mono.Security.dll \
  config.xml TheSwapper.bin.osx; do
  rm -rf "${TARGET:?}/$stale"
done
rm -rf "${TARGET:?}/mono"

echo "source: $SOURCE"
echo "target: $TARGET"

copy_entry TheSwapper.exe
copy_entry mainSettings.ini
copy_entry data
# The depot's osx/ folder holds the original x86_64 SDL2/FMOD slices, which the
# launcher prefers when Mono runs under Rosetta.
copy_entry osx

for dll in "$SOURCE"/*.dll; do
  [ -e "$dll" ] || continue
  is_runtime_owned "$(basename "$dll")" && continue
  copy_entry "$(basename "$dll")"
done

# Per-assembly mono DLL maps. Mono reads <assembly>.config alongside the assembly,
# and on macOS that is the only place a dllmap applies to a referenced assembly.
for config in "$SOURCE"/*.dll.config "$SOURCE"/*.exe.config; do
  [ -e "$config" ] || continue
  copy_entry "$(basename "$config")"
done

for entry in "$TARGET"/*.dll "$TARGET"/*.dll.config "$TARGET"/*.exe.config; do
  [ -e "$entry" ] || continue
  [ -e "$SOURCE/$(basename "$entry")" ] || rm -rf "$entry"
done

[ -f "$TARGET/TheSwapper.exe" ] || {
  echo "Sync failed: TheSwapper.exe missing from $TARGET" >&2
  exit 1
}

echo "done: $(du -sh "$TARGET" | cut -f1) in $TARGET"
echo "Next: make macos, then open the app bundle."
