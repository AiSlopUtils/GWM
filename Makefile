# GWM (Geo's Window Manager) — infinite-canvas compositing WM
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
PREFIX  ?= /usr/local

ARCH    := $(shell $(CC) -print-multiarch 2>/dev/null)
X11_PREFIX ?= $(if $(wildcard /opt/X11/include/X11/Xlib.h),/opt/X11,/usr)

# Use real headers when dev packages exist, else the vendored minimal ones.
HAVE_DAMAGE  := $(if $(wildcard $(X11_PREFIX)/include/X11/extensions/Xdamage.h),1,0)
HAVE_IMLIB2  := $(shell test -f /usr/include/Imlib2.h && echo 1 || echo 0)
HAVE_XINERAMA := $(if $(wildcard $(X11_PREFIX)/include/X11/extensions/Xinerama.h),1,0)

INC := -idirafter vendor
ifneq ($(X11_PREFIX),/usr)
INC += -I$(X11_PREFIX)/include
LDFLAGS += -L$(X11_PREFIX)/lib
endif

# Prefer development libraries and fall back to the versioned Linux runtime.
LIBDIRS := $(X11_PREFIX)/lib/$(ARCH) $(X11_PREFIX)/lib /lib/$(ARCH) /lib
devlib = $(wildcard $(foreach dir,$(LIBDIRS),$(dir)/lib$(1).so $(dir)/lib$(1).dylib))
runtime = $(firstword $(wildcard $(addsuffix /lib$(1).so.*,$(LIBDIRS))))
findlib = $(if $(call devlib,$(1)),-l$(1),$(or $(call runtime,$(1)),-l$(1)))

LIB_XCOMP  := $(call findlib,Xcomposite)
LIB_XREND  := $(call findlib,Xrender)
LIB_XTST   := $(call findlib,Xtst)
LIB_XDAM   := $(if $(filter 1,$(HAVE_DAMAGE)),$(call findlib,Xdamage),)
LIB_IMLIB  := $(if $(filter 1,$(HAVE_IMLIB2)),$(call findlib,Imlib2),)
LIB_XIN    := $(if $(filter 1,$(HAVE_XINERAMA)),$(call findlib,Xinerama),)

all: gwm

gwm: src/gwm.c
	$(CC) $(CFLAGS) $(INC) -DHAVE_DAMAGE=$(HAVE_DAMAGE) \
	  -DHAVE_IMLIB2=$(HAVE_IMLIB2) -DHAVE_XINERAMA=$(HAVE_XINERAMA) -o $@ $< \
	  $(LDFLAGS) -lX11 $(LIB_XREND) $(LIB_XCOMP) $(LIB_XDAM) $(LIB_IMLIB) $(LIB_XIN) -lm

tools: xdo demoapp

xdo: tools/xdo.c
	$(CC) $(CFLAGS) $(INC) -o $@ $< $(LDFLAGS) -lX11 $(LIB_XTST)

demoapp: tools/demoapp.c
	$(CC) $(CFLAGS) $(INC) -o $@ $< $(LDFLAGS) -lX11

test: gwm tools
	MAKE="$(MAKE)" CC="$(CC)" CFLAGS="$(CFLAGS) $(INC)" LDFLAGS="$(LDFLAGS) -lX11 $(LIB_XTST)" sh tests/run.sh

install: gwm
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/share/gwm/layouts"
	install -m755 gwm tools/gwm-dialpad "$(DESTDIR)$(PREFIX)/bin/"
	install -m644 tools/dialpad/layouts/gwm_zoom.py "$(DESTDIR)$(PREFIX)/share/gwm/layouts/"

clean:
	rm -f gwm xdo demoapp

.PHONY: all tools test install clean
