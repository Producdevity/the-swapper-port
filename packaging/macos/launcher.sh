#!/bin/bash
# The Swapper - macOS 64-bit launcher.
#
# The Steam macOS depot ships a 32-bit (i386) Mach-O launcher, which no macOS
# since Catalina can execute. The game itself is a .NET assembly, so this
# launcher runs the same TheSwapper.exe under a 64-bit Mono and maps the
# Windows-only native libraries to the shims built by "make macos".

set -u

SELF="$0"
while [ -L "$SELF" ]; do
  LINK="$(readlink "$SELF")"
  case "$LINK" in
    /*) SELF="$LINK" ;;
    *) SELF="$(dirname "$SELF")/$LINK" ;;
  esac
done
CONTENTS="$(cd "$(dirname "$SELF")/.." && pwd -P)"
RES="$CONTENTS/Resources"
LIBDIR="$RES/libs"
GAMEDATA="${SWAPPER_GAMEDATA:-$RES/gamedata}"
LOG="$RES/log.txt"
BREW="${HOMEBREW_PREFIX:-/opt/homebrew}"

# Nothing is written to disk unless asked for: SWAPPER_LOG=1 captures the
# launcher/game console output, SWAPPER_TRACE_NATIVE=1 additionally enables the
# engine's fmodex-diag.log. Both are off by default so a normal run is silent.
case "${SWAPPER_LOG:-}${SWAPPER_TRACE_NATIVE:-0}" in
  *1* | *verbose*) CAPTURE=1 ;;
  *) CAPTURE=0 ;;
esac

# Finder gives us a minimal PATH.
PATH="$PATH:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export PATH

mkdir -p "$RES"
if [ "$CAPTURE" = "1" ]; then
  : >"$LOG"
else
  rm -f "$LOG"
fi

# log() is for diagnostics; with no capture requested it is a no-op.
log() {
  [ "$CAPTURE" = "1" ] || return 0
  printf '%s\n' "$*" >>"$LOG"
}

die() {
  CAPTURE=1
  log "ERROR: $*"
  printf 'The Swapper: %s\n' "$*" >&2
  if [ ! -t 1 ] && command -v osascript >/dev/null 2>&1; then
    osascript -e "display alert \"The Swapper\" message \"$*
See $LOG\" as critical" >/dev/null 2>&1
  fi
  exit 1
}

# find_lib <names...>; prints the first existing path.
find_lib() {
  for CANDIDATE in "$@"; do
    [ -f "$CANDIDATE" ] && printf '%s\n' "$CANDIDATE" && return 0
  done
  return 1
}

HOST_ARCH="$(uname -m)"

# 64-bit Mono: Homebrew's build on Apple silicon, the Mono framework otherwise.
MONO_BIN="${SWAPPER_MONO:-}"
if [ -z "$MONO_BIN" ]; then
  MONO_BIN="$(command -v mono 2>/dev/null || true)"
fi
[ -n "$MONO_BIN" ] || die "Mono was not found. Install a 64-bit Mono with: brew install mono"

[ -f "$GAMEDATA/TheSwapper.exe" ] || die "No game data in $GAMEDATA. Run scripts/macos-sync-gamedata.sh to copy the Steam install."

# Native libraries. The Steam Mac depot carries the original x86_64 slices of
# SDL2 and FMOD, which are the best match when Mono itself is running under
# Rosetta; otherwise use the host (Homebrew) builds and the FMOD shim.
if [ "$HOST_ARCH" = "x86_64" ]; then
  SDL2="$(find_lib "$GAMEDATA/osx/libSDL2-2.0.0.dylib" "$LIBDIR/libSDL2-2.0.0.dylib" \
    "$BREW/lib/libSDL2-2.0.0.dylib" /usr/local/lib/libSDL2-2.0.0.dylib || true)"
  SDL2_IMAGE="$(find_lib "$GAMEDATA/osx/libSDL2_image-2.0.0.dylib" || true)"
  FMODEX="$(find_lib "$GAMEDATA/osx/libfmodex.dylib" "$LIBDIR/libfmodex.dylib" || true)"
else
  SDL2="$(find_lib "$BREW/lib/libSDL2-2.0.0.dylib" /usr/local/lib/libSDL2-2.0.0.dylib \
    "$LIBDIR/libSDL2-2.0.0.dylib" || true)"
  SDL2_IMAGE="$(find_lib "$BREW/lib/libSDL2_image-2.0.0.dylib" \
    /usr/local/lib/libSDL2_image-2.0.0.dylib "$LIBDIR/libSDL2_image-2.0.0.dylib" || true)"
  FMODEX="$(find_lib "$LIBDIR/libfmodex.dylib" || true)"
fi
SDL2_MIXER="$(find_lib "$BREW/lib/libSDL2_mixer-2.0.0.dylib" \
  /usr/local/lib/libSDL2_mixer-2.0.0.dylib "$LIBDIR/libSDL2_mixer-2.0.0.dylib" || true)"
SDL2_TTF="$(find_lib "$BREW/lib/libSDL2_ttf-2.0.0.dylib" \
  /usr/local/lib/libSDL2_ttf-2.0.0.dylib "$LIBDIR/libSDL2_ttf-2.0.0.dylib" || true)"
OPENGL="/System/Library/Frameworks/OpenGL.framework/Versions/A/OpenGL"
OPENAL="/System/Library/Frameworks/OpenAL.framework/Versions/A/OpenAL"

[ -n "$SDL2" ] || die "SDL2 was not found. Install it with: brew install sdl2 (or sdl2-compat)"
[ -n "$SDL2_IMAGE" ] || die "SDL2_image was not found. Install it with: brew install sdl2_image"
if [ -z "$FMODEX" ]; then
  die "No FMOD provider found: expected $LIBDIR/libfmodex.dylib (run 'make macos') or the steam depot's osx/libfmodex.dylib."
fi
if [ -z "$SDL2_MIXER" ] && [ "$FMODEX" = "$LIBDIR/libfmodex.dylib" ]; then
  log "warning: SDL2_mixer is missing, audio will stay silent (brew install sdl2_mixer)"
fi

# Render the mono DLL maps. Tokens left unresolved mean "optional, skip this line".
#
# Mono reads <assembly>.config next to each assembly, and on macOS an app-config
# dllmap only applies to the entry assembly, so every assembly that P/Invokes a
# Windows library needs its own copy. The template is a superset; entries for
# names an assembly never imports are inert.
TEMPLATE="$RES/config/TheSwapper.exe.config.template"
[ -f "$TEMPLATE" ] || die "Missing $TEMPLATE."
SED_ARGS=(-e "s|@LIBS@|$LIBDIR|g" -e "s|@OPENGL@|$OPENGL|g" -e "s|@OPENAL@|$OPENAL|g")
for PAIR in "SDL2:$SDL2" "SDL2_IMAGE:$SDL2_IMAGE" "SDL2_MIXER:$SDL2_MIXER" \
  "SDL2_TTF:$SDL2_TTF" "FMODEX:$FMODEX"; do
  TOKEN="${PAIR%%:*}"
  VALUE="${PAIR#*:}"
  [ -n "$VALUE" ] && SED_ARGS+=(-e "s|@$TOKEN@|$VALUE|g")
done

render_dllmap() {
  sed "${SED_ARGS[@]}" "$TEMPLATE" | grep -v '@[A-Z_][A-Z_]*@' >"$1" ||
    die "Could not write $1"
}

for ASSEMBLY in TheSwapper.exe 'SDL2#.dll' SDL2.dll MiniTK.dll TrueEngine.dll \
  OpenTK.dll OpenTK.Compatibility.dll Steamworks.NET.dll MonoGame.Framework.dll; do
  [ -f "$GAMEDATA/$ASSEMBLY" ] && render_dllmap "$GAMEDATA/$ASSEMBLY.config"
done
[ -f "$GAMEDATA/TheSwapper.exe.config" ] || die "Could not render the mono DLL map."

log "mono=$MONO_BIN arch=$HOST_ARCH sdl2=$SDL2 fmodex=$FMODEX"

# No MONO_PATH: Mono already probes the assembly's own directory, and the Steam
# depot keeps an obsolete Mono BCL next to the game that must not be picked up.
unset MONO_PATH
export MONO_MANAGED_WATCHER=1
export MONO_DISABLE_SHARED_AREA=1
# The shim dlopens these by absolute path; a bare soname is not resolvable on macOS.
export SWAPPER_SDL2_LIB="$SDL2"
[ -n "$SDL2_MIXER" ] && export SWAPPER_SDL2_MIXER_LIB="$SDL2_MIXER"
# Same knob as the Linux port, useful when triaging native calls.
export SWAPPER_TRACE_NATIVE="${SWAPPER_TRACE_NATIVE:-0}"

cd "$GAMEDATA" || die "Could not enter $GAMEDATA"

if [ "$CAPTURE" = "1" ]; then
  "$MONO_BIN" TheSwapper.exe "$@" >>"$LOG" 2>&1
else
  "$MONO_BIN" TheSwapper.exe "$@" >/dev/null 2>&1
fi
STATUS=$?

# The game terminates itself on purpose when quitting on macOS:
#   TE.ExitHelper.ExitForReal() -> Process.GetCurrentProcess().Kill()
# which surfaces as SIGKILL (137). That is a clean shutdown, not a failure, so
# stay quiet for it (and for a plain SIGTERM), and only complain about real
# failures such as 134/139.
case "$STATUS" in
  0 | 9 | 137 | 143) exit 0 ;;
esac

die "The game exited with status $STATUS."
