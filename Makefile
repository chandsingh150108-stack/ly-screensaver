CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -pedantic -D_POSIX_C_SOURCE=200809L
LDLIBS = -lX11 -lpam -lz

PREFIX ?= /usr/local
BINDIR = $(PREFIX)/bin
PAMDIR = /etc/pam.d

TARGET = ly-screensaver
SRC = src/main.c

all: $(TARGET)

$(TARGET): $(SRC) vendor/termbox2.h
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDLIBS)

clean:
	rm -f $(TARGET)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -Dm644 data/ly-screensaver.pam $(DESTDIR)$(PAMDIR)/ly-screensaver

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(PAMDIR)/ly-screensaver

.PHONY: all clean install uninstall
