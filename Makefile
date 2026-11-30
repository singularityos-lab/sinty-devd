BIN := sinty-devadm
DAEMON := sinty-devd
PREFIX ?= /usr
FOUNDATION ?= foundation
FOUNDATIONC ?= foundationc

.PHONY: all build test check install clean

all: build

build:
	$(FOUNDATION) build cli -o $(BIN)
	$(FOUNDATION) build . -o $(DAEMON)

test:
	cd core && $(FOUNDATION) test .

check:
	$(FOUNDATIONC) format --check . && $(FOUNDATIONC) lint .
	cd core && $(FOUNDATIONC) format --check . && $(FOUNDATIONC) lint .
	cd cli && $(FOUNDATIONC) format --check . && $(FOUNDATIONC) lint .

install: build
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	install -Dm755 $(DAEMON) $(DESTDIR)$(PREFIX)/libexec/$(DAEMON)
	install -Dm644 packaging/sinty-devd.service $(DESTDIR)$(PREFIX)/lib/systemd/system/sinty-devd.service

clean:
	rm -f $(BIN) $(DAEMON)
