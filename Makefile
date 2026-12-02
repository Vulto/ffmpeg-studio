# FFmpeg Studio — native (C23 + raylib) build.  Run `make help` for the targets.
CC      ?= cc
STD     := $(shell echo 'int main(void){return 0;}' | $(CC) -std=c23 -x c - -o /dev/null 2>/dev/null && echo c23 || echo c2x)
CFLAGS  ?= -O2 -pipe
CFLAGS  += -std=$(STD) -Wall -Wextra -Wno-format-truncation -D_GNU_SOURCE -Isrc -Ibuild
LDLIBS  := -lm -lpthread -ldl
# raylib's GLFW loads libX11/libGL itself at runtime: link only what is really used
LDFLAGS += -Wl,--as-needed

RAYLIB_DIR := third_party/raylib
ifneq ($(wildcard $(RAYLIB_DIR)/src/libraylib.a),)
  CFLAGS += -I$(RAYLIB_DIR)/src
  LDLIBS := $(RAYLIB_DIR)/src/libraylib.a -lGL -lX11 -lrt $(LDLIBS)
else
  CFLAGS += $(shell pkg-config --cflags raylib 2>/dev/null)
  LDLIBS := $(shell pkg-config --libs raylib 2>/dev/null || echo -lraylib) -lGL $(LDLIBS)
endif

# libav* (FFmpeg) and its codec libraries, all linked statically from third_party/deps/prefix,
# built from pinned sources by `make deps` (tools/build-deps.sh; permissive licences only, FFmpeg LGPL).
# SYSTEM_LIBAV=1 links the system's shared libav* instead (development only: the result is not self-contained).
LIBAV_PKGS := libavformat libavfilter libavcodec libswscale libswresample libavutil zlib
DEPS_DIR   := third_party/deps/prefix
ifeq ($(SYSTEM_LIBAV),1)
  CFLAGS += $(shell pkg-config --cflags $(LIBAV_PKGS) 2>/dev/null)
  LDLIBS := $(shell pkg-config --libs $(LIBAV_PKGS) 2>/dev/null) $(LDLIBS)
  LIBAV_KIND := system shared libraries (SYSTEM_LIBAV=1, not self-contained)
else ifneq ($(wildcard $(DEPS_DIR)/lib/libavcodec.a),)
  CFLAGS += -I$(DEPS_DIR)/include -DFFS_STATIC_LIBAV=1
  # libcurl + mbedTLS (Grok Imagine HTTPS) once the curl step of 'make deps' has run; else the curl program
  ifneq ($(wildcard $(DEPS_DIR)/lib/libcurl.a),)
    LIBAV_PKGS += libcurl
    CFLAGS += -DFFS_LIBCURL=1 -DCURL_STATICLIB
  endif
  LIBAV_RAW := $(shell PKG_CONFIG_LIBDIR=$(abspath $(DEPS_DIR))/lib/pkgconfig pkg-config --static --libs $(LIBAV_PKGS))
  # C++ runtime (libjxl, highway) and libatomic linked statically too; only glibc stays dynamic
  LDLIBS := $(filter-out -lstdc++ -latomic -lm -lpthread -pthread -ldl,$(LIBAV_RAW)) \
            -Wl,-Bstatic -lstdc++ -latomic -Wl,-Bdynamic $(LDLIBS)
  LDFLAGS += -static-libgcc
  LIBAV_KIND := static (third_party/deps)
  ifneq ($(wildcard $(DEPS_DIR)/lib/libffmpegcli.a),)
    CFLAGS += -DFFS_BUILTIN_FFMPEG=1
    LDLIBS := $(DEPS_DIR)/lib/libffmpegcli.a $(LDLIBS)
    LIBAV_KIND := static (third_party/deps) + built-in ffmpeg engine$(if $(filter libcurl,$(LIBAV_PKGS)), + libcurl/mbedTLS)
  endif
else
  $(if $(filter deps libav clean help raylib release,$(MAKECMDGOALS)),,$(error static libav* not built yet: run 'make deps' first (about 15-30 min, resumable), or SYSTEM_LIBAV=1 for a dev build))
endif

# In-app terminal panel: opt-in.  make TERMINAL=1  (or: make terminal)
TERMINAL ?= 0
ifeq ($(TERMINAL),1)
  CFLAGS += -DFFS_TERMINAL=1
  SKIP   := src/status.c
else
  CFLAGS += -DFFS_TERMINAL=0
  SKIP   := src/terminal.c
endif

# Real-ESRGAN built in (src/ai/*.cpp, run as `ffmpeg-studio --realesrgan`) once `make deps` has built ncnn
AI_SRC :=
ifneq ($(SYSTEM_LIBAV),1)
ifneq ($(wildcard $(DEPS_DIR)/lib/libncnn.a),)
  AI_SRC   := $(wildcard src/ai/*.cpp)
  CXXFLAGS_AI := -O2 -pipe -std=c++17 -Wall -Wextra -D_GNU_SOURCE -I$(DEPS_DIR)/include/ncnn $(filter -I%,$(CFLAGS))
  CFLAGS   += -DFFS_NCNN=1
  LDLIBS   := $(DEPS_DIR)/lib/libncnn.a $(DEPS_DIR)/lib/libglslang.a $(LDLIBS)
  LIBAV_KIND := $(LIBAV_KIND) + ncnn (Real-ESRGAN, RIFE)
endif
endif
AI_OBJ := $(patsubst src/ai/%.cpp,build/ai/%.o,$(AI_SRC))

PREFIX ?= /usr/local
BINDIR  = $(PREFIX)/bin

SRC  := $(filter-out $(SKIP),$(wildcard src/*.c))
OBJ  := $(patsubst src/%.c,build/%.o,$(SRC))
BIN  := ffmpeg-studio
FONTS := assets/fonts/Inter-Regular.ttf assets/fonts/Inter-Medium.ttf assets/fonts/IBMPlexMono-Regular.ttf

all: $(BIN)

# Rebuild everything when the flags change (e.g. switching TERMINAL=0/1):
# build/flags.stamp is rewritten only when its content differs.
FLAGS_LINE := $(CC) $(CFLAGS) $(LDFLAGS) $(LDLIBS)
build/flags.stamp: FORCE | build
	@echo '$(FLAGS_LINE)' | cmp -s - $@ || echo '$(FLAGS_LINE)' > $@

$(BIN): $(OBJ) $(AI_OBJ) build/flags.stamp $(wildcard $(DEPS_DIR)/lib/*.a)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(AI_OBJ) $(LDFLAGS) $(LDLIBS)
	@echo "built $(BIN) (terminal panel: $(if $(filter 1,$(TERMINAL)),on,off); libav: $(LIBAV_KIND))"

# upstream code kept as close to the original as possible (rife.cpp, warp.cpp): its harmless warnings are muted
AI_VENDORED_WNO := -Wno-unknown-pragmas -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-parameter -Wno-implicit-fallthrough
build/ai/rife.o build/ai/warp.o: CXXFLAGS_AI += $(AI_VENDORED_WNO)
build/ai/%.o: src/ai/%.cpp $(wildcard src/ai/*.h) build/flags.stamp | build
	@mkdir -p build/ai
	$(CXX) $(CXXFLAGS_AI) -c $< -o $@

build/%.o: src/%.c src/app.h src/icons_list.h build/assets.h build/flags.stamp | build
	$(CC) $(CFLAGS) -c $< -o $@

terminal:
	$(MAKE) TERMINAL=1

build/bin2c: tools/bin2c.c | build
	$(CC) -O2 -o $@ $<

build/assets.h: build/bin2c $(FONTS) assets/icons.png assets/app-icon.png
	build/bin2c $@ font_inter_regular assets/fonts/Inter-Regular.ttf \
	              font_inter_medium assets/fonts/Inter-Medium.ttf \
	              font_plex_mono assets/fonts/IBMPlexMono-Regular.ttf \
	              icons_png assets/icons.png \
	              app_icon_png assets/app-icon.png

build:
	mkdir -p build

raylib:
	@test -d $(RAYLIB_DIR) || git clone --depth 1 --branch 5.5 https://github.com/raysan5/raylib.git $(RAYLIB_DIR)
	$(MAKE) -C $(RAYLIB_DIR)/src PLATFORM=PLATFORM_DESKTOP RAYLIB_LIBTYPE=STATIC

# Static FFmpeg + zlib, libwebp, libaom, dav1d, libjxl, openh264 from pinned tags (resumable; see the script)
deps:
	tools/build-deps.sh
libav: deps

run: $(BIN)
	./$(BIN)

# Portable single file for any x86-64 Linux with glibc >= 2.28: built in a manylinux_2_28 container
# (podman or docker) → release/ffmpeg-studio-<version>-linux-x86_64 + .sha256 (see tools/release.sh)
release:
	tools/release.sh

# Symlink, not a copy: `ffs` always runs the binary you last built here.
# Does not build (so `doas make install` never leaves root-owned files) — run `make` first.
install:
	@test -x $(BIN) || { echo "$(BIN) not built yet: run 'make' (or 'make terminal') first"; exit 1; }
	mkdir -p $(DESTDIR)$(BINDIR)
	ln -sf $(abspath $(BIN)) $(DESTDIR)$(BINDIR)/ffs
	@echo "$(DESTDIR)$(BINDIR)/ffs -> $(abspath $(BIN))"

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/ffs

clean:
	rm -rf build $(BIN)

help:
	@echo "FFmpeg Studio (native) — make targets"
	@echo "  make                 build ./$(BIN) without the terminal panel (default)"
	@echo "  make TERMINAL=1      build with the in-app terminal panel"
	@echo "  make terminal        same as make TERMINAL=1"
	@echo "  make raylib          fetch + build raylib 5.5 into third_party/ (if not packaged)"
	@echo "  make deps            fetch + build static FFmpeg (LGPL) + codec libraries into third_party/deps (resumable)"
	@echo "  make SYSTEM_LIBAV=1  dev build against the system's shared libav* (not self-contained)"
	@echo "  make run             build and launch"
	@echo "  make release         portable stripped single file (glibc >= 2.28) built in a container → release/ (+ .sha256)"
	@echo "  doas make install    symlink $(BINDIR)/ffs -> $(abspath $(BIN))  (PREFIX=$(PREFIX))"
	@echo "  doas make uninstall  remove $(BINDIR)/ffs"
	@echo "  make clean           remove build/ and the binary"
	@echo "Switching TERMINAL rebuilds automatically (flags stamp)."

FORCE:

.PHONY: all terminal raylib deps libav run release install uninstall clean help FORCE
