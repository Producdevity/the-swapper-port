override CC := $(if $(filter default,$(origin CC)),aarch64-linux-gnu-gcc,$(CC))
BUILD_DIR ?= build
PACKAGE_DIR ?= $(BUILD_DIR)/package
RELEASE_DIR ?= $(BUILD_DIR)/release
PORT_DIR := $(PACKAGE_DIR)/ports/theswapper
LIB_DIR := $(BUILD_DIR)/libs.aarch64
TOOL_DIR := $(BUILD_DIR)/tools.aarch64
ZIP := $(BUILD_DIR)/theswapper.zip

CFLAGS ?= -O2
CFLAGS += -std=c11 -D_GNU_SOURCE -fPIC -Wall -Wextra -Werror -Wno-strict-prototypes
LDFLAGS ?=
LDFLAGS += -s

NATIVE_LIBS := \
  $(LIB_DIR)/libwindows_stub.so \
  $(LIB_DIR)/libsteam_api.so \
  $(LIB_DIR)/libsdkencryptedappticket.so \
  $(LIB_DIR)/libfmodex.so \
  $(LIB_DIR)/libtexture_astc.so

NATIVE_TOOLS := $(TOOL_DIR)/texture-astc-manifest

all: $(NATIVE_LIBS) $(NATIVE_TOOLS)

$(LIB_DIR):
	mkdir -p $@

$(TOOL_DIR):
	mkdir -p $@

$(LIB_DIR)/libwindows_stub.so: src/windows_stub.c | $(LIB_DIR)
	$(CC) $(CFLAGS) -shared $(LDFLAGS) -o $@ $<

$(LIB_DIR)/libsteam_api.so: src/steam_stub.c | $(LIB_DIR)
	$(CC) $(CFLAGS) -shared $(LDFLAGS) -o $@ $<

$(LIB_DIR)/libsdkencryptedappticket.so: src/steam_stub.c | $(LIB_DIR)
	$(CC) $(CFLAGS) -shared $(LDFLAGS) -o $@ $<

$(LIB_DIR)/libfmodex.so: src/fmodex_sdl_mixer.c | $(LIB_DIR)
	$(CC) $(CFLAGS) -shared $(LDFLAGS) -o $@ $< -ldl

$(LIB_DIR)/libtexture_astc.so: src/texture_astc_gl.c | $(LIB_DIR)
	$(CC) $(CFLAGS) -shared $(LDFLAGS) -o $@ $< -ldl

$(TOOL_DIR)/texture-astc-manifest: src/texture_astc_manifest.c | $(TOOL_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< -ldl -lm

package: all
	rm -rf "$(PACKAGE_DIR)"
	mkdir -p "$(PORT_DIR)"
	cp -R packaging/ports/theswapper/. "$(PORT_DIR)/"
	mkdir -p "$(PORT_DIR)/theswapper/gamedata" "$(PORT_DIR)/theswapper/libs.aarch64" \
	  "$(PORT_DIR)/theswapper/tools"
	cp $(NATIVE_LIBS) "$(PORT_DIR)/theswapper/libs.aarch64/"
	cp $(NATIVE_TOOLS) "$(PORT_DIR)/theswapper/tools/"
	find "$(PACKAGE_DIR)" -name .DS_Store -delete
	chmod +x "$(PORT_DIR)/theswapper/tools/setup" \
	  "$(PORT_DIR)/theswapper/tools/texture-astc-manifest" \
	  "$(PORT_DIR)/theswapper/tools/xdg-open"

zip: package
	rm -rf "$(RELEASE_DIR)"
	rm -f "$(ZIP)"
	mkdir -p "$(RELEASE_DIR)/theswapper"
	cp "$(PORT_DIR)/The Swapper.sh" "$(RELEASE_DIR)/"
	cp -R "$(PORT_DIR)/theswapper/." "$(RELEASE_DIR)/theswapper/"
	cp "$(PORT_DIR)/port.json" "$(RELEASE_DIR)/theswapper/port.json"
	cp "$(PORT_DIR)/gameinfo.xml" "$(RELEASE_DIR)/theswapper/gameinfo.xml"
	cp "$(PORT_DIR)/README.md" "$(RELEASE_DIR)/theswapper/theswapper.md"
	cp "$(PORT_DIR)/cover.png" "$(RELEASE_DIR)/theswapper/cover.png"
	cp "$(PORT_DIR)/screenshot.png" "$(RELEASE_DIR)/theswapper/screenshot.png"
	find "$(RELEASE_DIR)" -name .DS_Store -delete
	cd "$(RELEASE_DIR)" && zip -qr "../theswapper.zip" .

# macOS (64-bit). The Steam macOS depot is a 32-bit Mach-O build that no current
# macOS can execute, while TheSwapper.exe is a portable .NET assembly. These
# compatibility libraries let a 64-bit Mono host run the depot's own game code.
MACOS_CC ?= clang
MACOS_ARCHS ?= arm64
MACOS_DIR := $(BUILD_DIR)/macos
MACOS_APP := $(MACOS_DIR)/The Swapper (macOS).app
MACOS_RES := $(MACOS_APP)/Contents/Resources
MACOS_LIB_DIR := $(MACOS_RES)/libs
MACOS_CFLAGS ?= -O2
MACOS_CFLAGS += -std=c11 -D_GNU_SOURCE -fPIC -Wall -Wextra -Werror -Wno-strict-prototypes \
	-Wno-unused-parameter
MACOS_ARCH_FLAGS := $(addprefix -arch ,$(MACOS_ARCHS))
# Remember what the bundle was built for: "make macos-lib" on its own must not
# silently drop the x86_64 slices of a universal bundle.
MACOS_ARCH_STAMP := $(MACOS_RES)/archs.txt

macos:
	rm -rf "$(MACOS_APP)"
	mkdir -p "$(MACOS_APP)/Contents/MacOS" "$(MACOS_RES)/config" "$(MACOS_LIB_DIR)"
	$(MACOS_CC) -O2 -std=c11 -fPIC -w $(MACOS_ARCH_FLAGS) -c -o "$(MACOS_DIR)/stb_vorbis.o" src/stb_vorbis.c
	$(MACOS_CC) $(MACOS_CFLAGS) $(MACOS_ARCH_FLAGS) -c -o "$(MACOS_DIR)/fmodex_engine.o" src/fmodex_engine.c
	$(MACOS_CC) $(MACOS_ARCH_FLAGS) -dynamiclib -o "$(MACOS_LIB_DIR)/libfmodex.dylib" \
	  "$(MACOS_DIR)/fmodex_engine.o" "$(MACOS_DIR)/stb_vorbis.o" -lpthread
	$(MACOS_CC) $(MACOS_CFLAGS) $(MACOS_ARCH_FLAGS) -dynamiclib -o "$(MACOS_LIB_DIR)/libwindows_stub.dylib" src/windows_stub.c
	$(MACOS_CC) $(MACOS_CFLAGS) $(MACOS_ARCH_FLAGS) -dynamiclib -o "$(MACOS_LIB_DIR)/libsteam_api.dylib" src/steam_stub.c
	$(MACOS_CC) $(MACOS_CFLAGS) $(MACOS_ARCH_FLAGS) -dynamiclib -o "$(MACOS_LIB_DIR)/libsdkencryptedappticket.dylib" src/steam_stub.c
	cp packaging/macos/Info.plist "$(MACOS_APP)/Contents/Info.plist"
	cp packaging/macos/launcher.sh "$(MACOS_APP)/Contents/MacOS/TheSwapper"
	cp packaging/macos/config/TheSwapper.exe.config.template "$(MACOS_RES)/config/"
	chmod +x "$(MACOS_APP)/Contents/MacOS/TheSwapper"
	@printf '%s\n' $(MACOS_ARCHS) > "$(MACOS_ARCH_STAMP)"
	@printf 'Built %s (%s)\n' "$(MACOS_APP)" "$(MACOS_ARCHS)"
	@printf 'Next: scripts/macos-sync-gamedata.sh, then open the app bundle.\n'

# Inner loop: rebuild only the compatibility libraries inside the already
# assembled bundle, so game data (and the tester's install) survives.
macos-lib:
	@test -d "$(MACOS_LIB_DIR)" || { echo "no bundle at $(MACOS_APP); run 'make macos' first"; exit 1; }
	@set -e; \
	ARCHS="$(MACOS_ARCHS)"; \
	ORIGIN="$(origin MACOS_ARCHS)"; \
	if [ "$$ORIGIN" != "command line" ] && [ "$$ORIGIN" != "environment" ] && \
	   [ -f "$(MACOS_ARCH_STAMP)" ]; then \
	  ARCHS="$$(tr '\n' ' ' < "$(MACOS_ARCH_STAMP)")"; \
	  echo "macos-lib: keeping bundle architectures: $$ARCHS"; \
	fi; \
	FLAGS=""; \
	for a in $$ARCHS; do FLAGS="$$FLAGS -arch $$a"; done; \
	$(MACOS_CC) -O2 -std=c11 -fPIC -w $$FLAGS -c -o "$(MACOS_DIR)/stb_vorbis.o" src/stb_vorbis.c; \
	$(MACOS_CC) $(MACOS_CFLAGS) $$FLAGS -c -o "$(MACOS_DIR)/fmodex_engine.o" src/fmodex_engine.c; \
	$(MACOS_CC) $$FLAGS -dynamiclib -o "$(MACOS_LIB_DIR)/libfmodex.dylib" \
	  "$(MACOS_DIR)/fmodex_engine.o" "$(MACOS_DIR)/stb_vorbis.o" -lpthread; \
	$(MACOS_CC) $(MACOS_CFLAGS) $$FLAGS -dynamiclib -o "$(MACOS_LIB_DIR)/libwindows_stub.dylib" src/windows_stub.c; \
	$(MACOS_CC) $(MACOS_CFLAGS) $$FLAGS -dynamiclib -o "$(MACOS_LIB_DIR)/libsteam_api.dylib" src/steam_stub.c; \
	$(MACOS_CC) $(MACOS_CFLAGS) $$FLAGS -dynamiclib -o "$(MACOS_LIB_DIR)/libsdkencryptedappticket.dylib" src/steam_stub.c; \
	cp packaging/macos/launcher.sh "$(MACOS_APP)/Contents/MacOS/TheSwapper"; \
	cp packaging/macos/Info.plist "$(MACOS_APP)/Contents/Info.plist"; \
	cp packaging/macos/config/TheSwapper.exe.config.template "$(MACOS_RES)/config/"; \
	chmod +x "$(MACOS_APP)/Contents/MacOS/TheSwapper"; \
	for a in $$ARCHS; do echo "$$a"; done > "$(MACOS_ARCH_STAMP)"; \
	echo "rebuilt $(MACOS_LIB_DIR) for [$$ARCHS] and refreshed launcher/plist/config"

# Renders through SDL's disk driver and asserts on the result: no ears needed.
MACOS_SELFTEST_DIR := $(BUILD_DIR)/selftest

macos-selftest: macos-lib
	@mkdir -p "$(MACOS_SELFTEST_DIR)" && rm -f "$(MACOS_SELFTEST_DIR)"/*.raw
	$(MACOS_CC) -O1 -Wall $(MACOS_ARCH_FLAGS) -o "$(MACOS_SELFTEST_DIR)/audio_selftest" tests/audio_selftest.c
	cd "$(MACOS_SELFTEST_DIR)" && rm -f fmodex-diag.log && \
	  SDL_AUDIODRIVER=disk SDL_DISKAUDIOFILE="audio.raw" SDL_VIDEODRIVER=dummy \
	  SWAPPER_TRACE_NATIVE=1 \
	  SWAPPER_SDL2_LIB=$${SWAPPER_SDL2_LIB:-/opt/homebrew/lib/libSDL2-2.0.0.dylib} \
	  ./audio_selftest "$(CURDIR)/$(MACOS_LIB_DIR)/libfmodex.dylib" \
	  "$(CURDIR)/$(MACOS_RES)/gamedata/data/audio"

docker-build:
	docker build -t theswapper-port-build .
	docker run --rm -v "$$PWD":/src theswapper-port-build make clean all

clean:
	rm -rf "$(BUILD_DIR)"

.PHONY: all package zip macos macos-lib macos-selftest docker-build clean
