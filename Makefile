LUA ?= lua5.5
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
# Where libtam is: LIBTAM_PREFIX when you name it, then PKG_CONFIG_PATH, then
# the development install in ~/.local.
ifneq ($(LIBTAM_PREFIX),)
ifeq ($(wildcard $(LIBTAM_PREFIX)/lib/pkgconfig/libtam.pc),)
$(error LIBTAM_PREFIX=$(LIBTAM_PREFIX) has no lib/pkgconfig/libtam.pc)
endif
endif
export PKG_CONFIG_PATH := $(if $(LIBTAM_PREFIX),$(LIBTAM_PREFIX)/lib/pkgconfig:)$(if $(PKG_CONFIG_PATH),$(PKG_CONFIG_PATH):)$(HOME)/.local/lib/pkgconfig
LIBTAM_OK := $(shell $(PKG_CONFIG) --atleast-version=0.20.7 libtam 2>/dev/null && echo yes)
ifeq ($(LIBTAM_OK),)
$(error tam-hide needs libtam 0.20.7 or later; install it or add its pkg-config directory to PKG_CONFIG_PATH)
endif
LIBTAM_CFLAGS := $(shell $(PKG_CONFIG) --cflags libtam)
LIBTAM_LIBS := $(shell $(PKG_CONFIG) --libs libtam)
LIBTAM_ARCHIVE := $(wildcard $(shell $(PKG_CONFIG) --variable=libdir libtam)/libtam.a)
LIBTAM_KEYMAP_ARCHIVE := $(wildcard $(shell $(PKG_CONFIG) --variable=libdir libtam)/libtam-keymap.a)
# The text cover is drawn with libtam-tui.
LIBTAM_TUI := $(shell $(PKG_CONFIG) --variable=archives libtam-tui 2>/dev/null)
ifeq ($(LIBTAM_TUI),)
$(error tam-hide needs libtam-tui; install libtam 0.62.0 or later)
endif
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

LOCK_CORE_SRCS := src/wl_lock.c src/render.c src/lock_state.c src/power_policy.c src/auth.c src/auth_controller.c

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

# Each source is compiled once, and the programs and tests share the objects.
# The compiler records the headers. The generated ones must exist first.
OBJ := $(BUILD)/obj
SRC_CFLAGS = $(CFLAGS) -Isrc -I$(PROTO_DIR) $(WL_CFLAGS) $(ARGON2_CFLAGS) $(SYSTEMD_CFLAGS) -MMD -MP
PROTO_OBJS := $(PROTO_SRCS:$(PROTO_DIR)/%.c=$(OBJ)/%.o)
LOCK_CORE_OBJS := $(LOCK_CORE_SRCS:src/%.c=$(OBJ)/%.o) $(PROTO_OBJS)
HIDE_OBJS := $(OBJ)/tam-hide.o $(OBJ)/auth_pam.o $(OBJ)/tui_lock.o $(LOCK_CORE_OBJS)
HIDED_OBJS := $(addprefix $(OBJ)/,tam-hided.o controller.o vt.o passcode_store.o session_sync.o vt_prompt.o idle_watch.o sleep_watch.o desktop_lock.o)
HIDECTL_OBJS := $(addprefix $(OBJ)/,tam-hidectl.o passcode_store.o)

$(OBJ)/%.o: src/%.c Makefile | $(PROTO_HDRS)
	@mkdir -p $(@D)
	$(CC) $(SRC_CFLAGS) -c -o $@ $<

$(PROTO_OBJS): $(OBJ)/%.o: $(PROTO_DIR)/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(SRC_CFLAGS) -c -o $@ $<

$(OBJ)/tests/%.o: tests/%.c Makefile | $(PROTO_HDRS)
	@mkdir -p $(@D)
	$(CC) $(SRC_CFLAGS) -c -o $@ $<

# The controller waits less for a request when it is under test.
$(OBJ)/tests/controller.o: src/controller.c Makefile
	@mkdir -p $(@D)
	$(CC) $(SRC_CFLAGS) -DREQUEST_MS=100 -c -o $@ $<
$(OBJ)/tests/test_controller.o: private SRC_CFLAGS += -DREQUEST_MS=100

# These four print the version.
$(addprefix $(OBJ)/,tam-hide.o tam-hided.o vt.o vt_prompt.o): VERSION

-include $(wildcard $(OBJ)/*.d $(OBJ)/tests/*.d)

$(BUILD)/tam-hide: $(HIDE_OBJS) $(LIBTAM_TUI)
	$(CC) $(CFLAGS) -o $@ $(HIDE_OBJS) $(LIBTAM_TUI) $(WL_LIBS) $(PAM_LIBS)

$(BUILD)/tam-hided: $(HIDED_OBJS) $(LIBTAM_ARCHIVE)
	$(CC) $(CFLAGS) -o $@ $(HIDED_OBJS) $(LDFLAGS) $(ARGON2_LIBS) $(SYSTEMD_LIBS)

$(BUILD)/tam-hidectl: $(HIDECTL_OBJS) $(LIBTAM_ARCHIVE)
	$(CC) $(CFLAGS) -o $@ $(HIDECTL_OBJS) $(LDFLAGS) $(ARGON2_LIBS)

$(BUILD)/test_passcode_store: $(OBJ)/tests/test_passcode_store.o $(OBJ)/passcode_store.o
$(BUILD)/test_controller: $(addprefix $(OBJ)/,tests/test_controller.o tests/controller.o vt.o passcode_store.o auth_controller.o)
$(BUILD)/test_lock_state: $(OBJ)/tests/test_lock_state.o $(OBJ)/lock_state.o
$(BUILD)/test_power_policy: $(OBJ)/tests/test_power_policy.o $(OBJ)/power_policy.o
$(BUILD)/test_auth: $(OBJ)/tests/test_auth.o $(OBJ)/auth.o
$(BUILD)/test_vt_prompt: $(addprefix $(OBJ)/,tests/test_vt_prompt.o vt_prompt.o controller.o vt.o passcode_store.o)
$(BUILD)/test_idle_watch: $(OBJ)/tests/test_idle_watch.o $(OBJ)/idle_watch.o
$(addprefix $(BUILD)/,test_passcode_store test_controller test_lock_state test_power_policy test_auth test_vt_prompt test_idle_watch): $(LIBTAM_ARCHIVE)
	$(CC) $(CFLAGS) -o $@ $(filter %.o,$^) $(LDFLAGS) $(ARGON2_LIBS) -lutil

$(BUILD)/test_tui_lock: $(addprefix $(OBJ)/,tests/test_tui_lock.o tui_lock.o lock_state.o auth.o) $(LIBTAM_TUI)
	$(CC) $(CFLAGS) -o $@ $^ -lutil

$(BUILD)/test_wayland_lock: $(OBJ)/tests/test_wayland_lock.o $(LOCK_CORE_OBJS) $(LIBTAM_ARCHIVE) $(LIBTAM_KEYMAP_ARCHIVE)
	$(CC) $(CFLAGS) -o $@ $(filter %.o,$^) $(LDFLAGS) $(LIBTAM_KEYMAP_ARCHIVE) $(WL_LIBS)

test:
	+@$(RUN_SESSION) "tam-hide: test" $(MAKE) --no-print-directory _test

_test:
	+@$(RUN_STAGE) "Build unit tests" $(MAKE) $(PAR) --no-print-directory $(BUILD)/test_passcode_store $(BUILD)/test_controller $(BUILD)/test_vt_prompt $(BUILD)/test_lock_state $(BUILD)/test_power_policy $(BUILD)/test_auth $(BUILD)/test_idle_watch $(BUILD)/test_tui_lock $(BUILD)/test_wayland_lock
	@$(RUN_EACH) "Unit tests" $(addprefix ./$(BUILD)/,test_passcode_store test_controller test_vt_prompt test_lock_state test_power_policy test_auth test_idle_watch test_tui_lock)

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
