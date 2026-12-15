CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L
LDLIBS = -lX11 -lpam -lz

PREFIX ?= /usr/local
BINDIR = $(PREFIX)/bin
PAMDIR = /etc/pam.d

TARGET = ly-screensaver
SRC = src/main.c src/shared.c
OBJ = src/main.o src/shared.o

# Wayland backend (ext-session-lock-v1): auto-enabled when the
# toolchain is present. Override with `make WAYLAND=0`.
WAYLAND ?= auto
WL_PROTO_DIR := $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)
WL_SCANNER := $(shell command -v wayland-scanner 2>/dev/null)
HAVE_WL_DEPS := $(shell pkg-config --exists wayland-client wayland-protocols xkbcommon && echo yes)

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

ifeq ($(WAYLAND),1)
GEN = gen/ext-session-lock-v1-client-protocol.h gen/ext-session-lock-v1-protocol.c
CFLAGS += -DHAVE_WAYLAND -Igen $(shell pkg-config --cflags wayland-client xkbcommon)
LDLIBS += $(shell pkg-config --libs wayland-client xkbcommon)
OBJ += src/wayland.o gen/ext-session-lock-v1-protocol.o
endif

all: $(TARGET)

$(OBJ): $(GEN)

$(TARGET): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c src/shared.h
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
