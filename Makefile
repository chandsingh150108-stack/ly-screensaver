CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L $(shell pkg-config --cflags xft 2>/dev/null)
LDLIBS = -lX11 -lpam $(shell pkg-config --libs xft 2>/dev/null || echo "-lXft -lfontconfig")

PREFIX ?= /usr/local
BINDIR = $(PREFIX)/bin
SAVERDIR = /usr/lib/xfce4-screensaver
DESKTOPDIR = /usr/share/applications/screensavers

TARGET = ly-screensaver
SRC = src/main.c

all: $(TARGET)

$(TARGET): $(SRC) vendor/termbox2.h
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDLIBS)

clean:
	rm -f $(TARGET)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(SAVERDIR)/$(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -Dm644 data/xfce-ly-screensaver.desktop $(DESTDIR)$(DESKTOPDIR)/xfce-ly-screensaver.desktop

uninstall:
	rm -f $(DESTDIR)$(SAVERDIR)/$(TARGET)
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(DESKTOPDIR)/xfce-ly-screensaver.desktop

.PHONY: all clean install uninstall
