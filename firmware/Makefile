CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
FWDIR ?= /lib/firmware

TARGET = as11loader
SRCS = as11loader.c

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -o $@ $<

install: $(TARGET)
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	@if [ -f as11loader.bin ]; then \
		install -d $(DESTDIR)$(FWDIR); \
		install -m 644 as11loader.bin $(DESTDIR)$(FWDIR)/as11loader.bin; \
		echo "Installed as11loader.bin to $(DESTDIR)$(FWDIR)/as11loader.bin"; \
	fi

clean:
	rm -f $(TARGET)

.PHONY: all install clean
