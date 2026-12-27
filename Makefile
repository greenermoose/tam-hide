LUA ?= lua
TIMING ?= 1
export TIMING

# The timer needs Lua 5.5 with the bit and ffi modules that tam-moon installs.
# Without them, or with "make MAKE_TIMER=", the same stages run without
# progress lines, times, stall checks or the block on sudo and pkexec in tests.
ifneq ($(origin MAKE_TIMER),command line)
MAKE_TIMER  := $(LUA) $(CURDIR)/tools/make-timer.lua
ifneq ($(shell TAM_MAKE_STAGE_WAIT_FILE= $(MAKE_TIMER) wait true >/dev/null 2>&1 && echo yes),yes)
MAKE_TIMER  :=
ifeq ($(MAKELEVEL),0)
$(warning no timing, stall checks or root block: $(LUA) cannot load bit and ffi; install tam-moon)
endif
endif
endif
RUN_SESSION  = $(if $(MAKE_TIMER),$(MAKE_TIMER) session,sh -c 'shift; exec "$$@"' _)
RUN_STAGE    = $(if $(MAKE_TIMER),$(MAKE_TIMER) run,sh -c 'shift; exec "$$@"' _)
RUN_EACH     = $(if $(MAKE_TIMER),$(MAKE_TIMER) each,sh -c 'shift; for c; do sh -c "$$c" || exit 1; done' _)
# Build stages use every CPU, or share the jobs of an outer "make -j".
JOBS        ?= $(shell nproc)
PAR          = $(if $(findstring jobserver,$(MAKEFLAGS)),,-j$(JOBS))

CC ?= gcc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
PREFIX ?= $(HOME)/.local
USE_SYSTEMD ?= 1
VERSION := $(shell tr -d '[:space:]' < VERSION)

CFLAGS ?= -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror -O2 -g
CFLAGS += -DTAM_HIDE_VERSION=\"$(VERSION)\"
LDFLAGS ?=

WL_PKGS := wayland-client cairo pangocairo
WL_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(WL_PKGS))
WL_LIBS := $(shell $(PKG_CONFIG) --libs $(WL_PKGS)) -lm
ARGON2_CFLAGS := $(shell $(PKG_CONFIG) --cflags libargon2)
ARGON2_LIBS := $(shell $(PKG_CONFIG) --libs libargon2)
PAM_LIBS := -lpam
ifeq ($(USE_SYSTEMD),1)
SYSTEMD_PC := $(if $(shell $(PKG_CONFIG) --exists libsystemd 2>/dev/null && echo yes),libsystemd,libelogind)
# sd_session_get_leader() came with version 254.
SYSTEMD_CFLAGS := -DTAM_HIDE_HAVE_SYSTEMD=1 $(if $(shell $(PKG_CONFIG) --atleast-version=254 $(SYSTEMD_PC) && echo yes),-DTAM_HIDE_HAVE_LEADER=1) $(shell $(PKG_CONFIG) --cflags $(SYSTEMD_PC))
SYSTEMD_LIBS := $(shell $(PKG_CONFIG) --libs $(SYSTEMD_PC))
else
SYSTEMD_CFLAGS :=
SYSTEMD_LIBS :=
endif

# libtam (sockets, atomic writes, clock), linked statically. 0.14.0 or later:
# its socket line reader wipes request bytes, which may be passcodes.
export PKG_CONFIG_PATH := $(HOME)/.local/lib/pkgconfig$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH))
LIBTAM_OK := $(shell $(PKG_CONFIG) --atleast-version=0.20.7 libtam 2>/dev/null && echo yes)
ifeq ($(LIBTAM_OK),)
$(error tam-hide needs libtam 0.20.7 or later; install it or add its pkg-config directory to PKG_CONFIG_PATH)
endif
LIBTAM_CFLAGS := $(shell $(PKG_CONFIG) --cflags libtam)
LIBTAM_LIBS := $(shell $(PKG_CONFIG) --libs libtam)
LIBTAM_ARCHIVE := $(wildcard $(shell $(PKG_CONFIG) --variable=libdir libtam)/libtam.a)
LIBTAM_KEYMAP_ARCHIVE := $(wildcard $(shell $(PKG_CONFIG) --variable=libdir libtam)/libtam-keymap.a)
CFLAGS += $(LIBTAM_CFLAGS)
LDFLAGS += $(LIBTAM_LIBS)

SESSION_LOCK_XML := protocols/ext-session-lock-v1.xml
IDLE_NOTIFY_XML := protocols/ext-idle-notify-v1.xml
OUTPUT_POWER_XML := protocols/wlr-output-power-management-unstable-v1.xml

BUILD := build
PROTO_DIR := $(BUILD)/protocols
SESSION_LOCK_H := $(PROTO_DIR)/ext-session-lock-v1-client-protocol.h
SESSION_LOCK_C := $(PROTO_DIR)/ext-session-lock-v1-protocol.c
IDLE_NOTIFY_H := $(PROTO_DIR)/ext-idle-notify-v1-client-protocol.h
IDLE_NOTIFY_C := $(PROTO_DIR)/ext-idle-notify-v1-protocol.c
OUTPUT_POWER_H := $(PROTO_DIR)/wlr-output-power-management-unstable-v1-client-protocol.h
OUTPUT_POWER_C := $(PROTO_DIR)/wlr-output-power-management-unstable-v1-protocol.c

PROTO_HDRS := $(SESSION_LOCK_H) $(IDLE_NOTIFY_H) $(OUTPUT_POWER_H)
PROTO_SRCS := $(SESSION_LOCK_C) $(IDLE_NOTIFY_C) $(OUTPUT_POWER_C)

LOCK_CORE_SRCS := src/wl_lock.c src/render.c src/lock_state.c src/power_policy.c src/auth.c src/auth_controller.c $(PROTO_SRCS)
LOCK_CORE_HDRS := src/wl_lock.h src/render.h src/lock_state.h src/power_policy.h src/auth.h src/auth_controller.h $(PROTO_HDRS)

.PHONY: all _all test _test test-headless _test-headless test-vm _test-vm install _install install-seat _install-seat clean _clean

all:
	+@$(RUN_SESSION) "tam-hide: all" $(MAKE) --no-print-directory _all

_all:
	+@$(RUN_STAGE) "Build tam-hide binaries" $(MAKE) $(PAR) --no-print-directory $(BUILD)/tam-hide $(BUILD)/tam-hided $(BUILD)/tam-hidectl

$(BUILD) $(PROTO_DIR):
	mkdir -p $@

$(SESSION_LOCK_H): $(SESSION_LOCK_XML) | $(PROTO_DIR)
	$(WAYLAND_SCANNER) client-header $< $@

$(SESSION_LOCK_C): $(SESSION_LOCK_XML) | $(PROTO_DIR)
	$(WAYLAND_SCANNER) private-code $< $@

$(IDLE_NOTIFY_H): $(IDLE_NOTIFY_XML) | $(PROTO_DIR)
	$(WAYLAND_SCANNER) client-header $< $@

$(IDLE_NOTIFY_C): $(IDLE_NOTIFY_XML) | $(PROTO_DIR)
	$(WAYLAND_SCANNER) private-code $< $@

$(OUTPUT_POWER_H): $(OUTPUT_POWER_XML) | $(PROTO_DIR)
	$(WAYLAND_SCANNER) client-header $< $@

$(OUTPUT_POWER_C): $(OUTPUT_POWER_XML) | $(PROTO_DIR)
	$(WAYLAND_SCANNER) private-code $< $@

$(BUILD)/tam-hide: $(LIBTAM_ARCHIVE) $(LIBTAM_KEYMAP_ARCHIVE) src/tam-hide.c src/auth_pam.c $(LOCK_CORE_SRCS) $(LOCK_CORE_HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -I$(PROTO_DIR) $(WL_CFLAGS) -o $@ \
		src/tam-hide.c src/auth_pam.c $(LOCK_CORE_SRCS) $(LDFLAGS) $(LIBTAM_KEYMAP_ARCHIVE) $(WL_LIBS) $(PAM_LIBS)

$(BUILD)/tam-hided: $(LIBTAM_ARCHIVE) src/tam-hided.c src/controller.c src/vt.c src/passcode_store.c src/session_sync.c src/vt_prompt.c src/controller.h src/vt.h src/passcode_store.h src/session_sync.h src/vt_prompt.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(ARGON2_CFLAGS) $(SYSTEMD_CFLAGS) -o $@ \
		src/tam-hided.c src/controller.c src/vt.c src/passcode_store.c src/session_sync.c src/vt_prompt.c $(LDFLAGS) $(ARGON2_LIBS) $(SYSTEMD_LIBS)

$(BUILD)/tam-hidectl: $(LIBTAM_ARCHIVE) src/tam-hidectl.c src/passcode_store.c src/passcode_store.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(ARGON2_CFLAGS) -o $@ \
		src/tam-hidectl.c src/passcode_store.c $(LDFLAGS) $(ARGON2_LIBS)

$(BUILD)/test_passcode_store: tests/test_passcode_store.c src/passcode_store.c src/passcode_store.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(ARGON2_CFLAGS) -o $@ \
		tests/test_passcode_store.c src/passcode_store.c $(LDFLAGS) $(ARGON2_LIBS)

$(BUILD)/test_controller: tests/test_controller.c src/controller.c src/vt.c src/passcode_store.c src/auth_controller.c src/controller.h src/vt.h src/passcode_store.h src/auth_controller.h | $(BUILD)
	$(CC) $(CFLAGS) -DREQUEST_MS=100 -Isrc $(ARGON2_CFLAGS) -o $@ \
		tests/test_controller.c src/controller.c src/vt.c src/passcode_store.c src/auth_controller.c $(LDFLAGS) $(ARGON2_LIBS)

$(BUILD)/test_lock_state: tests/test_lock_state.c src/lock_state.c src/lock_state.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/test_lock_state.c src/lock_state.c $(LDFLAGS)

$(BUILD)/test_power_policy: tests/test_power_policy.c src/power_policy.c src/power_policy.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/test_power_policy.c src/power_policy.c $(LDFLAGS)

$(BUILD)/test_auth: tests/test_auth.c src/auth.c src/auth.h src/lock_state.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/test_auth.c src/auth.c $(LDFLAGS)

$(BUILD)/test_vt_prompt: tests/test_vt_prompt.c src/vt_prompt.c src/controller.c src/vt.c src/passcode_store.c src/vt_prompt.h src/controller.h src/vt.h src/passcode_store.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(ARGON2_CFLAGS) -o $@ \
		tests/test_vt_prompt.c src/vt_prompt.c src/controller.c src/vt.c src/passcode_store.c $(LDFLAGS) $(ARGON2_LIBS) -lutil

$(BUILD)/test_wayland_lock: tests/test_wayland_lock.c $(LOCK_CORE_SRCS) $(LOCK_CORE_HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -I$(PROTO_DIR) $(WL_CFLAGS) -o $@ \
		tests/test_wayland_lock.c $(LOCK_CORE_SRCS) $(LDFLAGS) $(LIBTAM_KEYMAP_ARCHIVE) $(WL_LIBS)

test:
	+@$(RUN_SESSION) "tam-hide: test" $(MAKE) --no-print-directory _test

_test:
	+@$(RUN_STAGE) "Build unit tests" $(MAKE) $(PAR) --no-print-directory $(BUILD)/test_passcode_store $(BUILD)/test_controller $(BUILD)/test_vt_prompt $(BUILD)/test_lock_state $(BUILD)/test_power_policy $(BUILD)/test_auth $(BUILD)/test_wayland_lock
	@$(RUN_EACH) "Unit tests" $(addprefix ./$(BUILD)/,test_passcode_store test_controller test_vt_prompt test_lock_state test_power_policy test_auth)

test-headless:
	+@$(RUN_SESSION) "tam-hide: test-headless" $(MAKE) --no-print-directory _test-headless

_test-headless:
	+@$(RUN_STAGE) "Build headless test" $(MAKE) $(PAR) --no-print-directory $(BUILD)/test_wayland_lock $(BUILD)/tam-hide
	@$(RUN_STAGE) "Headless tam-pane tests" ./tests/test_tam_pane_headless.sh

# Locks and unlocks in a virtual machine of each rootstock. Needs KVM and the
# saved root file systems; see tests/vm.lua.
ROOTSTOCKS ?= alpine void arch gentoo
test-vm:
	+@$(RUN_SESSION) "tam-hide: test-vm" $(MAKE) --no-print-directory _test-vm

_test-vm:
	@$(RUN_STAGE) "Virtual machines" $(LUA) tests/vm.lua all $(ROOTSTOCKS)

install:
	+@$(RUN_SESSION) "tam-hide: install" $(MAKE) --no-print-directory _install

_install:
	+@$(RUN_STAGE) "Build tam-hide" $(MAKE) $(PAR) --no-print-directory $(BUILD)/tam-hide
	@$(RUN_STAGE) "Install tam-hide" install -Dm755 $(BUILD)/tam-hide $(DESTDIR)$(PREFIX)/bin/tam-hide

install-seat:
	+@$(RUN_SESSION) "tam-hide: install-seat" $(MAKE) --no-print-directory _install-seat

_install-seat:
	+@$(RUN_STAGE) "Build seat binaries" $(MAKE) $(PAR) --no-print-directory $(BUILD)/tam-hided $(BUILD)/tam-hidectl
	@$(RUN_STAGE) "Install seat binaries" sh -c 'install -Dm755 $(BUILD)/tam-hided $(DESTDIR)$(PREFIX)/bin/tam-hided && install -Dm755 $(BUILD)/tam-hidectl $(DESTDIR)$(PREFIX)/bin/tam-hidectl'

clean:
	+@$(RUN_SESSION) "tam-hide: clean" $(MAKE) --no-print-directory _clean

_clean:
	@$(RUN_STAGE) "Remove build output" rm -rf $(BUILD)
