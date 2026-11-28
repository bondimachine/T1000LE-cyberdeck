# Replace the system SDL libraries with builds that draw into /dev/fb0, so the
# packaged dosbox, dosbox-x and other SDL programs show on the T1000LE LCD
# (through t1kfb) with no X. See README section 6.
#
#   sudo make install     deps, fetch, build, and replace the system SDLs
#   sudo make uninstall   go back to the distro's SDLs
#   make clean            delete the build tree (next install rebuilds)
#
# Run `sudo make install` again any time to reinstall.
#
# How the replacement works: each library is copied into the system library
# directory under a higher version number than the distro's file (for
# example libSDL2-2.0.so.99.0.0). ldconfig points the soname link
# (libSDL2-2.0.so.0) at the highest version, so every program loads ours.
# That also survives apt upgrades of the SDL packages, because their
# ldconfig trigger picks ours again. Nothing from the packages is deleted.
#
#   - SDL 1.2 (libSDL-1.2.so.0) with fbcon only: draws to /dev/fb0.
#   - SDL 2 (libSDL2-2.0.so.0) with DirectFB only (DirectFB's fbdev system
#     draws to /dev/fb0). Uses the distro's libdirectfb-dev if there is one;
#     otherwise builds DirectFB2 (the maintained fork) and its fluxcomp tool
#     and installs it under /usr/local.
# Both leave out X11, Wayland and KMS: this machine has no X.

SDL2_BRANCH ?= SDL2
B           := build
STAGE       := $(abspath $(B))/stage
JOBS        := $(shell nproc 2>/dev/null || echo 2)
LIBDIR      := /usr/lib/$(shell gcc -print-multiarch 2>/dev/null)
OURVER      := 99.0.0

APT_DEPS := build-essential autoconf automake libtool pkg-config git cmake \
            meson ninja-build libasound2-dev libudev-dev
# Optional: the distro's DirectFB (else DirectFB2 is built); PulseAudio/PipeWire.
APT_OPTIONAL := libdirectfb-dev libpulse-dev

DFB_PREFIX  := /usr/local
DFB_ETC     := $(DFB_PREFIX)/etc

all: $(B)/sdl12.stamp $(B)/sdl2.stamp

deps:
	apt-get install -y $(APT_DEPS)
	for p in $(APT_OPTIONAL); do apt-get install -y $$p || echo "note: $$p not available"; done

# --- SDL 1.2 with fbcon -----------------------------------------------------
$(B)/SDL-1.2:
	mkdir -p $(B)
	git clone --depth 1 https://github.com/libsdl-org/SDL-1.2.git $@

# patches/sdl12-fbcon-remap.patch: the Pi firmware framebuffer moves its
# buffer on every mode set, so SDL must map it again (otherwise: black screen).
SDL12_PATCHES := $(wildcard patches/sdl12-*.patch)

$(B)/sdl12.stamp: $(SDL12_PATCHES) | $(B)/SDL-1.2
	for p in $(SDL12_PATCHES); do \
	    git -C $(B)/SDL-1.2 apply --reverse --check $(abspath $$p) 2>/dev/null || \
	    git -C $(B)/SDL-1.2 apply $(abspath $$p) || exit 1; \
	done
	cd $(B)/SDL-1.2 && ./configure --prefix=$(STAGE) --enable-shared --disable-static \
	    --enable-video-fbcon --disable-video-x11 --disable-video-directfb \
	    --disable-video-opengl --disable-video-dga \
	    --disable-esd --disable-arts --disable-nas --enable-alsa
	@grep -q '^#define SDL_VIDEO_DRIVER_FBCON 1' $(B)/SDL-1.2/include/SDL_config.h || \
	    { echo "error: SDL 1.2 configure left out the fbcon driver (see $(B)/SDL-1.2/config.log)" >&2; exit 1; }
	$(MAKE) -C $(B)/SDL-1.2 -j$(JOBS)
	$(MAKE) -C $(B)/SDL-1.2 install
	touch $@

# --- DirectFB: the distro's, or DirectFB2 built from source ----------------
# fluxcomp is only needed to build DirectFB2; it stays in the build tree.
# DirectFB2's NEON code is 32-bit ARM assembly and doesn't build on aarch64,
# hence -Dneon=false (the plain C code is used instead).
$(B)/flux:
	mkdir -p $(B)
	git clone --depth 1 https://github.com/deniskropp/flux.git $@

$(B)/fluxcomp.stamp: | $(B)/flux
	cd $(B)/flux && autoreconf -fi && ./configure --prefix=$(abspath $(B))/tools
	$(MAKE) -C $(B)/flux -j$(JOBS)
	$(MAKE) -C $(B)/flux install
	touch $@

$(B)/DirectFB2:
	mkdir -p $(B)
	git clone --depth 1 https://github.com/directfb2/DirectFB2.git $@

$(B)/directfb.stamp:
	if pkg-config --exists directfb; then \
	    echo "using DirectFB $$(pkg-config --modversion directfb) from the system"; \
	else \
	    $(MAKE) $(B)/fluxcomp.stamp $(B)/DirectFB2 && \
	    meson setup --wipe $(B)/DirectFB2/build $(B)/DirectFB2 \
	        -Dprefix=$(DFB_PREFIX) -Dfbdev=true -Dlinux_input=true -Dneon=false \
	        -Dconstructors=true -Dfluxcomp=$(abspath $(B))/tools/bin/fluxcomp && \
	    meson compile -C $(B)/DirectFB2/build && \
	    meson install -C $(B)/DirectFB2/build && ldconfig && \
	    pkg-config --exists directfb; \
	fi
	touch $@

# --- SDL 2 with DirectFB ----------------------------------------------------
$(B)/SDL2:
	mkdir -p $(B)
	git clone --depth 1 -b $(SDL2_BRANCH) https://github.com/libsdl-org/SDL.git $@

$(B)/sdl2.stamp: $(B)/directfb.stamp | $(B)/SDL2
	cmake -S $(B)/SDL2 -B $(B)/SDL2/build -DCMAKE_BUILD_TYPE=Release \
	    -DCMAKE_INSTALL_PREFIX=$(STAGE) -DSDL_STATIC=OFF -DSDL_TEST=OFF \
	    -DSDL_DIRECTFB=ON -DSDL_DIRECTFB_SHARED=OFF \
	    -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF -DSDL_OPENGL=OFF \
	    -DSDL_OPENGLES=OFF -DSDL_VULKAN=OFF
	@grep -rqs '^#define SDL_VIDEO_DRIVER_DIRECTFB 1' $(B)/SDL2/build --include=SDL_config.h || \
	    { echo "error: SDL 2 was configured without the DirectFB driver" >&2; exit 1; }
	cmake --build $(B)/SDL2/build -j$(JOBS)
	cmake --install $(B)/SDL2/build
	touch $@

# --- install: replace the system libraries ---------------------------------
# $(call replace,soname): copy the staged library in as soname.OURVER, run
# ldconfig, and check that the soname now resolves to it.
define replace
	install -m 644 "$$(readlink -f $(STAGE)/lib/$(1))" $(LIBDIR)/$(basename $(1)).$(OURVER)
	ldconfig
	@if [ "$$(readlink -f $(LIBDIR)/$(1))" = "$(LIBDIR)/$(basename $(1)).$(OURVER)" ]; then \
	    echo "$(LIBDIR)/$(1) -> ours"; \
	else \
	    echo "error: $(LIBDIR)/$(1) still points to $$(readlink -f $(LIBDIR)/$(1))" >&2; exit 1; \
	fi
endef

install: deps
	@[ -d "$(LIBDIR)" ] || { echo "no system library dir $(LIBDIR)" >&2; exit 1; }
	$(MAKE) all
	$(call replace,libSDL-1.2.so.0)
	$(call replace,libSDL2-2.0.so.0)
	@# The distro's DirectFB reads /etc/directfbrc, DirectFB2 $(DFB_ETC)/directfbrc.
	@for d in /etc $(DFB_ETC); do \
	    if [ -e $$d/directfbrc ]; then echo "note: keeping the existing $$d/directfbrc"; \
	    else install -D -m 644 directfbrc $$d/directfbrc; fi; \
	done

# Draws test bars with SDL 1.2, to check the framebuffer without DOSBox.
fbtest: fbtest.c $(B)/sdl12.stamp
	$(CC) -O2 -Wall -o $@ fbtest.c $$($(STAGE)/bin/sdl-config --cflags --libs) \
	    -Wl,-rpath,$(STAGE)/lib

uninstall:
	rm -f $(LIBDIR)/libSDL-1.2.so.$(OURVER) $(LIBDIR)/libSDL2-2.0.so.$(OURVER)
	if [ -d $(B)/DirectFB2/build ]; then ninja -C $(B)/DirectFB2/build uninstall; fi
	ldconfig
	@ls -l $(LIBDIR)/libSDL-1.2.so.0 $(LIBDIR)/libSDL2-2.0.so.0 2>/dev/null || true

clean:
	rm -rf $(B) fbtest

.PHONY: all deps install uninstall clean
