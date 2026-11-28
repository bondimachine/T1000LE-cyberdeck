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
#     draws to /dev/fb0). Skipped with a warning if libdirectfb-dev isn't
#     available.
# Both leave out X11, Wayland and KMS: this machine has no X.

SDL2_BRANCH ?= SDL2
B           := build
STAGE       := $(abspath $(B))/stage
JOBS        := $(shell nproc 2>/dev/null || echo 2)
LIBDIR      := /usr/lib/$(shell gcc -print-multiarch 2>/dev/null)
OURVER      := 99.0.0

APT_DEPS := build-essential autoconf automake libtool pkg-config git cmake \
            libasound2-dev libudev-dev
# Optional: SDL 2 needs DirectFB; PulseAudio/PipeWire output if available.
APT_OPTIONAL := libdirectfb-dev libpulse-dev

all: $(B)/sdl12.stamp $(B)/sdl2.stamp

deps:
	apt-get install -y $(APT_DEPS)
	for p in $(APT_OPTIONAL); do apt-get install -y $$p || echo "note: $$p not available"; done

# --- SDL 1.2 with fbcon -----------------------------------------------------
$(B)/SDL-1.2:
	mkdir -p $(B)
	git clone --depth 1 https://github.com/libsdl-org/SDL-1.2.git $@

$(B)/sdl12.stamp: | $(B)/SDL-1.2
	cd $(B)/SDL-1.2 && ./configure --prefix=$(STAGE) --enable-shared --disable-static \
	    --enable-video-fbcon --disable-video-x11 --disable-video-directfb \
	    --disable-video-opengl --disable-video-dga \
	    --disable-esd --disable-arts --disable-nas --enable-alsa
	$(MAKE) -C $(B)/SDL-1.2 -j$(JOBS)
	$(MAKE) -C $(B)/SDL-1.2 install
	touch $@

# --- SDL 2 with DirectFB ----------------------------------------------------
$(B)/SDL2:
	mkdir -p $(B)
	git clone --depth 1 -b $(SDL2_BRANCH) https://github.com/libsdl-org/SDL.git $@

# No stamp when DirectFB is missing, so the next install tries again.
$(B)/sdl2.stamp: | $(B)/SDL2
	if pkg-config --exists directfb; then \
	    cmake -S $(B)/SDL2 -B $(B)/SDL2/build -DCMAKE_BUILD_TYPE=Release \
	        -DCMAKE_INSTALL_PREFIX=$(STAGE) -DSDL_STATIC=OFF -DSDL_TEST=OFF \
	        -DSDL_DIRECTFB=ON -DSDL_DIRECTFB_SHARED=OFF \
	        -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF -DSDL_OPENGL=OFF \
	        -DSDL_OPENGLES=OFF -DSDL_VULKAN=OFF && \
	    cmake --build $(B)/SDL2/build -j$(JOBS) && \
	    cmake --install $(B)/SDL2/build && touch $@; \
	else \
	    echo "warning: DirectFB not found (libdirectfb-dev); skipping SDL 2." >&2; \
	    echo "         SDL 2 programs such as dosbox-x won't reach the framebuffer." >&2; \
	fi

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
	if [ -f $(B)/sdl2.stamp ]; then $(MAKE) install-sdl2; fi
	@if [ -e /etc/directfbrc ]; then \
	    echo "note: keeping the existing /etc/directfbrc (see sdl/directfbrc)"; \
	else install -m 644 directfbrc /etc/directfbrc; fi

install-sdl2:
	$(call replace,libSDL2-2.0.so.0)

uninstall:
	rm -f $(LIBDIR)/libSDL-1.2.so.$(OURVER) $(LIBDIR)/libSDL2-2.0.so.$(OURVER)
	ldconfig
	@ls -l $(LIBDIR)/libSDL-1.2.so.0 $(LIBDIR)/libSDL2-2.0.so.0 2>/dev/null || true

clean:
	rm -rf $(B)

.PHONY: all deps install install-sdl2 uninstall clean
