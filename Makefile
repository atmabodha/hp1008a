CC      ?= clang
CFLAGS  ?= -O2 -Wall -Wextra -Wno-deprecated-declarations
PREFIX  ?= /usr/local
LIBEXEC := $(PREFIX)/libexec/hp1008
BUILD   := build

.PHONY: all clean check test install uninstall

all: $(BUILD)/rastertohp1008 $(BUILD)/hp1008-usbd

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/rastertohp1008: src/rastertohp1008.c | $(BUILD)
	$(CC) $(CFLAGS) src/rastertohp1008.c -o $@ -lcups -lm
	codesign --force --sign - $@

$(BUILD)/hp1008-usbd: src/hp1008_usbd.c | $(BUILD)
	$(CC) $(CFLAGS) src/hp1008_usbd.c -o $@ -framework IOKit -framework CoreFoundation
	codesign --force --sign - $@

check: all
	cupstestppd -W filters ppd/hp-laser-1008a.ppd

test: all
	python3 tests/test_spl3.py

install: all
	./scripts/install.sh

uninstall:
	./scripts/uninstall.sh

clean:
	rm -rf $(BUILD)
