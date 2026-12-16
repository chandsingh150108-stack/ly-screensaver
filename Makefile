CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L
LDFLAGS ?=
LDLIBS = -lpam -lz

PREFIX ?= /usr/local
BINDIR = $(PREFIX)/bin
PAMDIR = /etc/pam.d

TARGET = ly-screensaver
OBJ = src/main.o src/shared.o src/signals.o src/builtin_font.o

# X11 backend: optional. Auto-detected when headers/libs are present;
# override with `make X11=0` (Wayland/TTY-only) or `make X11=1`.
X11 ?= auto
X11_CFLAGS := $(shell pkg-config --cflags x11 2>/dev/null)
X11_LIBS := $(shell pkg-config --libs x11 2>/dev/null)
ifeq ($(strip $(X11_LIBS)),)
X11_CFLAGS :=
X11_LIBS := -lX11
endif
HAVE_X11_DEPS := $(shell pkg-config --exists x11 2>/dev/null && echo yes)
ifeq ($(HAVE_X11_DEPS),)
HAVE_X11_DEPS := $(shell printf '#include <X11/Xlib.h>\n' | $(CC) -x c -E - >/dev/null 2>&1 && echo yes)
endif

ifeq ($(X11),auto)
ifeq ($(HAVE_X11_DEPS),yes)
X11 := 1
else
X11 := 0
endif
endif
ifeq ($(filter $(X11),0 1),)
$(error X11 must be auto, 0 or 1)
endif
ifeq ($(X11),1)
ifeq ($(HAVE_X11_DEPS),yes)
else
$(error X11=1 requested but libX11 headers were not found)
endif
endif

# Wayland backend (ext-session-lock-v1): auto-enabled when the
# toolchain is present. Override with `make WAYLAND=0` or WAYLAND=1.
WAYLAND ?= auto
WL_PROTO_DIR := $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)
WL_SCANNER := $(shell command -v wayland-scanner 2>/dev/null)
HAVE_WL_DEPS := $(shell pkg-config --exists wayland-client wayland-protocols xkbcommon && echo yes)
WL_CFLAGS := $(shell pkg-config --cflags wayland-client xkbcommon 2>/dev/null)
WL_LIBS := $(shell pkg-config --libs wayland-client xkbcommon 2>/dev/null)

ifeq ($(WAYLAND),auto)
ifeq ($(HAVE_WL_DEPS),yes)
ifneq ($(WL_SCANNER),)
ifneq ($(WL_PROTO_DIR),)
WAYLAND := 1
else
WAYLAND := 0
endif
else
WAYLAND := 0
endif
else
WAYLAND := 0
endif
endif
ifeq ($(filter $(WAYLAND),0 1),)
$(error WAYLAND must be auto, 0 or 1)
endif
ifeq ($(WAYLAND),1)
ifeq ($(HAVE_WL_DEPS),yes)
ifneq ($(WL_SCANNER),)
ifneq ($(WL_PROTO_DIR),)
else
$(error WAYLAND=1 requested but wayland-protocols XML was not found)
endif
else
$(error WAYLAND=1 requested but wayland-scanner was not found)
endif
else
$(error WAYLAND=1 requested but wayland-client/wayland-protocols/xkbcommon development packages were not found)
endif
endif

ifeq ($(X11),1)
CFLAGS += -DHAVE_X11 $(X11_CFLAGS)
LDLIBS += $(X11_LIBS)
OBJ += src/x11.o
endif

ifeq ($(WAYLAND),1)
GEN = gen/ext-session-lock-v1-client-protocol.h gen/ext-session-lock-v1-protocol.c
CFLAGS += -DHAVE_WAYLAND -Igen $(WL_CFLAGS)
LDLIBS += $(WL_LIBS)
OBJ += src/wayland.o gen/ext-session-lock-v1-protocol.o
endif

all: $(TARGET)

$(OBJ): $(GEN) src/shared.h src/signals.h
src/main.o: src/x11.h vendor/termbox2.h
src/shared.o: src/builtin_font.h
src/x11.o: src/x11.h
src/wayland.o: src/wayland.h

$(TARGET): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

gen/ext-session-lock-v1-client-protocol.h: $(WL_PROTO_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml
	mkdir -p gen
	$(WL_SCANNER) client-header $< $@

gen/ext-session-lock-v1-protocol.c: $(WL_PROTO_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml
	mkdir -p gen
	$(WL_SCANNER) private-code $< $@

gen/ext-session-lock-v1-protocol.o: gen/ext-session-lock-v1-protocol.c gen/ext-session-lock-v1-client-protocol.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) src/*.o gen/*.o gen/*.h gen/*.c

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -Dm644 data/ly-screensaver.pam $(DESTDIR)$(PAMDIR)/ly-screensaver

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(PAMDIR)/ly-screensaver

.PHONY: all clean install uninstall
