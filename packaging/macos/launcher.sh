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
    osascript -e 'on run argv' \
      -e 'display alert "The Swapper" message (item 1 of argv) as critical' \
      -e 'end run' -- "$*
See $LOG" >/dev/null 2>&1
  fi
  exit 1
}

# arch_ok <file>: does this Mach-O contain a slice we can load?
arch_ok() {
  [ -f "$1" ] || return 1
  local archs
  archs="$(lipo -archs "$1" 2>/dev/null || true)"
  [ -n "$archs" ] || return 1
  case " $archs " in
    *" $HOST_ARCH "*) return 0 ;;
  esac
  # Rosetta reports x86_64 but can load 32-bit-only slices of universal files
  [ "$HOST_ARCH" = "x86_64" ] && case " $archs " in *" i386 "*) return 0 ;; esac
  return 1
}

# find_lib <names...>; prints the first path that exists *and* matches the host.
find_lib() {
  for CANDIDATE in "$@"; do
    if arch_ok "$CANDIDATE"; then
      printf '%s\n' "$CANDIDATE"
      return 0
    fi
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
  SDL2_IMAGE="$(find_lib "$GAMEDATA/osx/libSDL2_image-2.0.0.dylib" \
    "$BREW/lib/libSDL2_image-2.0.0.dylib" /usr/local/lib/libSDL2_image-2.0.0.dylib || true)"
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
# Render the mono DLL maps. Tokens left unresolved mean "optional, skip this line".
#
# Mono reads <assembly>.config next to each assembly, and on macOS an app-config
# dllmap only applies to the entry assembly, so every assembly that P/Invokes a
# Windows library needs its own copy. The template is a superset; entries for
# names an assembly never imports are inert.
TEMPLATE="$RES/config/TheSwapper.exe.config.template"
[ -f "$TEMPLATE" ] || die "Missing $TEMPLATE."
# Replacement text, not a pattern: escape backslash, the & back-reference and
# the delimiter, or a path containing them corrupts the DLL map.
sed_escape() {
  printf '%s' "$1" | sed -e 's/[\\&|]/\\&/g'
}

SED_ARGS=(-e "s|@LIBS@|$(sed_escape "$LIBDIR")|g" -e "s|@OPENGL@|$(sed_escape "$OPENGL")|g" \
  -e "s|@OPENAL@|$(sed_escape "$OPENAL")|g")
for PAIR in "SDL2:$SDL2" "SDL2_IMAGE:$SDL2_IMAGE" "SDL2_MIXER:$SDL2_MIXER" \
  "SDL2_TTF:$SDL2_TTF" "FMODEX:$FMODEX"; do
  TOKEN="${PAIR%%:*}"
  VALUE="${PAIR#*:}"
  [ -n "$VALUE" ] && SED_ARGS+=(-e "s|@$TOKEN@|$(sed_escape "$VALUE")|g")
done

# Only touch the file when the rendered content actually changed, so a normal
# launch writes nothing on disk.
render_dllmap() {
  local out="$1" tmp
  tmp="$(mktemp "${out}.XXXXXX")" || die "Could not create $out"
  sed "${SED_ARGS[@]}" "$TEMPLATE" | grep -v '@[A-Z_][A-Z_]*@' >"$tmp" ||
    die "Could not render $out"
  if cmp -s "$tmp" "$out" 2>/dev/null; then
    rm -f "$tmp"
  else
    mv "$tmp" "$out" || die "Could not write $out"
  fi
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
