BIN := sinty-devadm
DAEMON := sinty-devd
PREFIX ?= /usr
FOUNDATION ?= foundation
OUT ?= build
FOUNDATIONC ?= foundationc

.PHONY: all build test check install clean

all: build

build:
	$(FOUNDATION) build . -o $(OUT)

test:
	$(FOUNDATION) test .

check:
	$(FOUNDATIONC) format --check core && $(FOUNDATIONC) lint core
	$(FOUNDATIONC) format --check sinty-devadm && $(FOUNDATIONC) lint sinty-devadm
	$(FOUNDATIONC) format --check sinty-devd && $(FOUNDATIONC) lint sinty-devd

install: build
	install -Dm755 $(OUT)/$(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	install -Dm755 $(OUT)/$(DAEMON) $(DESTDIR)$(PREFIX)/libexec/$(DAEMON)
	install -Dm644 packaging/sinty-devd.service $(DESTDIR)$(PREFIX)/lib/systemd/system/sinty-devd.service

clean:
	rm -rf $(OUT)
