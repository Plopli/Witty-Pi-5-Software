CC := gcc
CFLAGS ?= -std=gnu11 -O2 -Wall -Wextra '-ffile-prefix-map=$(CURDIR)=.'
DPKG ?= dpkg-deb --root-owner-group

WP5LIB_HEADER := wp5lib.h
CONTROL_FILE := debpkg/DEBIAN/control

VERSION_MAJOR := $(shell awk '/^[[:space:]]*#define[[:space:]]+SOFTWARE_VERSION_MAJOR[[:space:]]+/ {print $$NF; exit}' $(WP5LIB_HEADER))
VERSION_MINOR := $(shell awk '/^[[:space:]]*#define[[:space:]]+SOFTWARE_VERSION_MINOR[[:space:]]+/ {print $$NF; exit}' $(WP5LIB_HEADER))
VERSION_PATCH := $(shell awk '/^[[:space:]]*#define[[:space:]]+SOFTWARE_VERSION_PATCH[[:space:]]+/ {print $$NF; exit}' $(WP5LIB_HEADER))

SOFTWARE_VERSION := $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)
DEB_VERSION_SUFFIX ?= .plopli1
DEB_REVISION ?= 1
DEB_VERSION := $(SOFTWARE_VERSION)$(DEB_VERSION_SUFFIX)-$(DEB_REVISION)

TARGET_MACHINE := $(shell $(CC) -dumpmachine 2>/dev/null)
ifeq ($(patsubst aarch64%,,$(TARGET_MACHINE)),)
DEB_ARCH ?= arm64
else ifeq ($(patsubst x86_64%,,$(TARGET_MACHINE)),)
DEB_ARCH ?= amd64
else ifeq ($(patsubst arm%,,$(TARGET_MACHINE)),)
DEB_ARCH ?= armhf
else
DEB_ARCH ?= $(shell dpkg --print-architecture)
endif

DEB_FILE := wp5_$(DEB_VERSION)_$(DEB_ARCH).deb

.PHONY: all clean debpkg test

all: wp5d wp5 wp5ctl debpkg

debpkg: wp5d wp5 wp5ctl
	@set -eu; \
	STAGE_DIR="$$(mktemp -d /tmp/wp5-debpkg.XXXXXX)"; \
	trap 'rm -rf "$$STAGE_DIR"' EXIT; \
	mkdir -p "$$STAGE_DIR/DEBIAN" "$$STAGE_DIR/usr/bin" "$$STAGE_DIR/lib/systemd/system" \
		"$$STAGE_DIR/etc/default" "$$STAGE_DIR/etc/logrotate.d"; \
	cp debpkg/DEBIAN/control debpkg/DEBIAN/install debpkg/DEBIAN/conffiles \
		debpkg/DEBIAN/postinst debpkg/DEBIAN/prerm debpkg/DEBIAN/postrm "$$STAGE_DIR/DEBIAN/"; \
	cp wp5d wp5 wp5ctl "$$STAGE_DIR/usr/bin/"; \
	cp wp5d.service wp5d_poweroff.service wp5d_reboot.service "$$STAGE_DIR/lib/systemd/system/"; \
	cp debpkg/etc/default/wp5d "$$STAGE_DIR/etc/default/wp5d"; \
	cp debpkg/etc/logrotate.d/wp5d "$$STAGE_DIR/etc/logrotate.d/wp5d"; \
	chmod 0755 "$$STAGE_DIR" "$$STAGE_DIR/DEBIAN" \
		"$$STAGE_DIR/DEBIAN/postinst" "$$STAGE_DIR/DEBIAN/prerm" "$$STAGE_DIR/DEBIAN/postrm" \
		"$$STAGE_DIR/usr" "$$STAGE_DIR/usr/bin" \
		"$$STAGE_DIR/usr/bin/wp5d" "$$STAGE_DIR/usr/bin/wp5" "$$STAGE_DIR/usr/bin/wp5ctl" \
		"$$STAGE_DIR/lib" "$$STAGE_DIR/lib/systemd" "$$STAGE_DIR/lib/systemd/system" \
		"$$STAGE_DIR/etc" "$$STAGE_DIR/etc/default" "$$STAGE_DIR/etc/logrotate.d"; \
	chmod 0644 "$$STAGE_DIR/DEBIAN/control" "$$STAGE_DIR/DEBIAN/install" "$$STAGE_DIR/DEBIAN/conffiles" \
		"$$STAGE_DIR/lib/systemd/system/"*.service \
		"$$STAGE_DIR/etc/default/wp5d" "$$STAGE_DIR/etc/logrotate.d/wp5d"; \
	sed -i 's/^Version:.*/Version: $(DEB_VERSION)/' "$$STAGE_DIR/DEBIAN/control"; \
	sed -i 's/^Architecture:.*/Architecture: $(DEB_ARCH)/' "$$STAGE_DIR/DEBIAN/control"; \
	size_kb=$$(du -sk "$$STAGE_DIR/usr" "$$STAGE_DIR/lib" "$$STAGE_DIR/etc" | awk '{sum += $$1} END {print sum + 0}'); \
	if grep -q '^Installed-Size:' "$$STAGE_DIR/DEBIAN/control"; then \
		sed -i "s/^Installed-Size:.*/Installed-Size: $$size_kb/" "$$STAGE_DIR/DEBIAN/control"; \
	else \
		printf 'Installed-Size: %s\n' "$$size_kb" >> "$$STAGE_DIR/DEBIAN/control"; \
	fi; \
	$(DPKG) --build "$$STAGE_DIR" "$(DEB_FILE)"

wp5: wp5.c wp5lib.o wp5dst.o wp5ota.o wp5ops.o wp5proto.o wp5rpc.o
	$(CC) $(CFLAGS) -o wp5 wp5.c wp5lib.o wp5dst.o wp5ota.o wp5ops.o wp5proto.o wp5rpc.o -lm

wp5ctl: wp5ctl.c wp5rpc.o wp5proto.o wp5ops.o wp5ota.o wp5lib.o wp5dst.o
	$(CC) $(CFLAGS) -o wp5ctl wp5ctl.c wp5rpc.o wp5proto.o wp5ops.o wp5ota.o wp5lib.o wp5dst.o -lm

wp5d: wp5d.c wp5lib.o wp5dst.o wp5ota.o wp5ops.o wp5proto.o wp5d_api.o wp5rpc.o
	$(CC) $(CFLAGS) -o wp5d wp5d.c wp5lib.o wp5dst.o wp5ota.o wp5ops.o wp5proto.o wp5d_api.o wp5rpc.o -lm

wp5rpc.o: wp5rpc.c wp5rpc.h wp5d_api.h wp5ops.h wp5ota.h wp5proto.h wp5lib.h wp5dst.h
	$(CC) $(CFLAGS) -c wp5rpc.c -o wp5rpc.o

wp5d_api.o: wp5d_api.c wp5d_api.h wp5ops.h wp5ota.h wp5proto.h wp5lib.h wp5dst.h
	$(CC) $(CFLAGS) -c wp5d_api.c -o wp5d_api.o

wp5proto.o: wp5proto.c wp5proto.h
	$(CC) $(CFLAGS) -c wp5proto.c -o wp5proto.o

wp5ops.o: wp5ops.c wp5ops.h wp5ota.h wp5lib.h wp5dst.h wp5proto.h
	$(CC) $(CFLAGS) -c wp5ops.c -o wp5ops.o

wp5ota.o: wp5ota.c wp5ota.h wp5lib.h
	$(CC) $(CFLAGS) -c wp5ota.c -o wp5ota.o

wp5lib.o: wp5lib.c wp5lib.h wp5dst.h
	$(CC) $(CFLAGS) -c wp5lib.c -o wp5lib.o

wp5dst.o: wp5dst.c wp5dst.h
	$(CC) $(CFLAGS) -c wp5dst.c -o wp5dst.o

clean:
	rm -f *.deb
	rm -f debpkg/usr/bin/wp5d
	rm -f debpkg/usr/bin/wp5
	rm -f debpkg/lib/systemd/system/wp5d.service
	rm -f debpkg/lib/systemd/system/wp5d_poweroff.service
	rm -f debpkg/lib/systemd/system/wp5d_reboot.service
	rm -f wp5
	rm -f wp5ctl
	rm -f wp5d
	rm -f wp5lib.o wp5dst.o wp5ota.o wp5ops.o wp5proto.o wp5d_api.o wp5rpc.o
	rm -f tests/test_dst tests/test_wp5ota tests/test_wp5lib tests/test_wp5d tests/test_wp5ops tests/test_wp5proto tests/test_wp5rpc tests/test_wp5ctl tests/test_wp5 tests/wp5ota_test.o tests/wp5lib_test.o tests/wp5ops_test.o tests/wp5proto_test.o tests/wp5d_api_test.o tests/wp5rpc_test.o tests/wp5ctl_test.o tests/wp5_test.o

# Host-side tests; do not require Raspberry Pi hardware or an I2C adapter.
SANITIZE ?= 1
TEST_BASE_CFLAGS := -std=gnu11 -Wall -Wextra -Werror
ifeq ($(SANITIZE),1)
TEST_SAN_FLAGS := -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
TEST_CFLAGS := $(TEST_BASE_CFLAGS) $(TEST_SAN_FLAGS)
TEST_LDFLAGS := -fsanitize=address,undefined
else
TEST_CFLAGS := $(TEST_BASE_CFLAGS)
TEST_LDFLAGS :=
endif

test:
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_dst tests/test_dst.c wp5dst.c $(TEST_LDFLAGS)
	./tests/test_dst
	rm -f tests/test_dst
	$(CC) $(TEST_CFLAGS) -I. -c wp5ota.c -o tests/wp5ota_test.o
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5ota tests/test_wp5ota.c tests/wp5ota_test.o $(TEST_LDFLAGS)
	./tests/test_wp5ota
	$(CC) $(TEST_CFLAGS) -I. -c wp5lib.c -o tests/wp5lib_test.o
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5lib tests/test_wp5lib.c tests/mock_wp5.c wp5dst.c tests/wp5lib_test.o tests/wp5ota_test.o $(TEST_LDFLAGS)
	./tests/test_wp5lib
	$(CC) $(TEST_CFLAGS) -I. -c wp5ops.c -o tests/wp5ops_test.o
	$(CC) $(TEST_CFLAGS) -I. -c wp5proto.c -o tests/wp5proto_test.o
	$(CC) $(TEST_CFLAGS) -I. -c wp5d_api.c -o tests/wp5d_api_test.o
	$(CC) $(TEST_CFLAGS) -I. -c wp5rpc.c -o tests/wp5rpc_test.o
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5d tests/test_wp5d.c tests/mock_wp5.c wp5dst.c tests/wp5lib_test.o tests/wp5ota_test.o tests/wp5ops_test.o tests/wp5proto_test.o tests/wp5d_api_test.o tests/wp5rpc_test.o -lm $(TEST_LDFLAGS)
	./tests/test_wp5d
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5ops tests/test_wp5ops.c tests/mock_wp5.c wp5dst.c tests/wp5lib_test.o tests/wp5ota_test.o tests/wp5ops_test.o tests/wp5proto_test.o -lm $(TEST_LDFLAGS)
	./tests/test_wp5ops
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5proto tests/test_wp5proto.c tests/wp5proto_test.o -lm $(TEST_LDFLAGS)
	./tests/test_wp5proto
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5rpc tests/test_wp5rpc.c tests/mock_wp5.c wp5dst.c tests/wp5lib_test.o tests/wp5ota_test.o tests/wp5ops_test.o tests/wp5proto_test.o tests/wp5d_api_test.o tests/wp5rpc_test.o -lm -lpthread $(TEST_LDFLAGS)
	./tests/test_wp5rpc
	$(CC) $(TEST_CFLAGS) -DWP5CTL_TEST_BUILD -I. -c wp5ctl.c -o tests/wp5ctl_test.o
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5ctl tests/test_wp5ctl.c tests/wp5ctl_test.o tests/mock_wp5.c wp5dst.c tests/wp5lib_test.o tests/wp5ota_test.o tests/wp5ops_test.o tests/wp5proto_test.o tests/wp5d_api_test.o tests/wp5rpc_test.o -lm -lpthread $(TEST_LDFLAGS)
	./tests/test_wp5ctl
	$(CC) $(TEST_CFLAGS) -DWP5_TEST_BUILD -I. -c wp5.c -o tests/wp5_test.o
	$(CC) $(TEST_CFLAGS) -I. -o tests/test_wp5 tests/test_wp5.c tests/wp5_test.o tests/mock_wp5.c wp5dst.c tests/wp5lib_test.o tests/wp5ota_test.o tests/wp5ops_test.o tests/wp5proto_test.o tests/wp5d_api_test.o tests/wp5rpc_test.o -lm -lpthread $(TEST_LDFLAGS)
	./tests/test_wp5
	rm -f tests/test_wp5ota tests/test_wp5lib tests/test_wp5d tests/test_wp5ops tests/test_wp5proto tests/test_wp5rpc tests/test_wp5ctl tests/test_wp5 tests/wp5ota_test.o tests/wp5lib_test.o tests/wp5ops_test.o tests/wp5proto_test.o tests/wp5d_api_test.o tests/wp5rpc_test.o tests/wp5ctl_test.o tests/wp5_test.o
