CXX      ?= g++
CC       ?= gcc
AR       ?= ar
BUILD    ?= dev

ifeq ($(BUILD),release)
OPTFLAGS := -O3
STRIP    := -s
else
OPTFLAGS := -O2 -g1
STRIP    :=
endif

CXXFLAGS := $(OPTFLAGS) -std=c++20 -Iinclude -pthread -Wall -Wextra -Wno-unused-parameter -Wno-unused-function
DEPFLAGS := -MMD -MP
LDFLAGS  := -pthread

TARGET          := mako
DAEMON_TARGET   := mako-daemon
WATCHDOG_TARGET := mako-watchdog
DASH_TARGET     := mako-dash
COMPAT          := cg-har warp-harness

HAS_GTK4        := $(shell pkg-config --exists gtk4 2>/dev/null && echo 1 || echo 0)
ifeq ($(HAS_GTK4),1)
GTK4_CFLAGS     := $(shell pkg-config --cflags gtk4)
GTK4_LIBS       := $(shell pkg-config --libs gtk4)
DASH_ALL        := $(DASH_TARGET)
else
GTK4_CFLAGS     :=
GTK4_LIBS       :=
DASH_ALL        :=
endif

BUILD_DIR := build/$(BUILD)
OBJ_DIR   := $(BUILD_DIR)/obj
LIB_DIR   := $(BUILD_DIR)/lib

include mk/core.mk
include mk/tui.mk
include mk/runtime.mk
include mk/daemon.mk
include mk/storage.mk
include mk/warpgrid_vt.mk
include mk/supervisor.mk
include mk/watchdog.mk
include mk/ecosystem.mk

# Avoid compiling libvterm_backend.cpp twice (it requires $(LIBVTERM_INC) and lives in libmako_vterm.a)
TUI_CORE_SRCS := $(filter-out $(VTERM_CPP_SRCS),$(TUI_SRCS))

RUNTIME_CORE_SRCS := $(filter-out src/runtime/pty_shell.cpp,$(RUNTIME_SRCS))
CORE_OBJS         := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(CORE_SRCS))
TUI_OBJS          := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TUI_CORE_SRCS))
RUNTIME_OBJS      := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(RUNTIME_CORE_SRCS))
CLI_OBJS          := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(CLI_SRCS))
CLI_LIB_OBJS      := $(filter-out $(OBJ_DIR)/src/cli/main.o,$(CLI_OBJS))
DAEMON_LIB_OBJS   := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(DAEMON_LIB_SRCS) src/runtime/pty_shell.cpp)
DAEMON_MAIN_OBJ   := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(DAEMON_MAIN_SRC))
STORAGE_CPP_OBJS  := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(STORAGE_SRCS))
SQLITE_OBJ        := $(OBJ_DIR)/third_party/sqlite/sqlite3.o
WARPGRID_OBJS     := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(WARPGRID_SRCS))
LIBVTERM_C_OBJS   := $(patsubst %.c,$(OBJ_DIR)/%.o,$(LIBVTERM_C_SRCS))
VTERM_CPP_OBJS    := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(VTERM_CPP_SRCS))
SUPERVISOR_OBJS   := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(SUPERVISOR_SRCS))
WATCHDOG_LIB_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(WATCHDOG_LIB_SRCS))
WATCHDOG_MAIN_OBJ := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(WATCHDOG_MAIN_SRC))
ECOSYSTEM_OBJS    := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(ECOSYSTEM_SRCS))
ifeq ($(HAS_GTK4),1)
DASH_OBJ          := $(OBJ_DIR)/src/dash/mako_dash_gtk.o
else
DASH_OBJ          :=
endif

LIB_CORE       := $(LIB_DIR)/libmako_core.a
LIB_TUI        := $(LIB_DIR)/libmako_tui.a
LIB_RUNTIME    := $(LIB_DIR)/libmako_runtime.a
LIB_DAEMON     := $(LIB_DIR)/libmako_daemon.a
LIB_STORAGE    := $(LIB_DIR)/libmako_storage.a
LIB_WARPGRID   := $(LIB_DIR)/libmako_warpgrid.a
LIB_VTERM      := $(LIB_DIR)/libmako_vterm.a
LIB_SUPERVISOR := $(LIB_DIR)/libmako_supervisor.a
LIB_WATCHDOG   := $(LIB_DIR)/libmako_watchdog.a
LIB_ECOSYSTEM  := $(LIB_DIR)/libmako_ecosystem.a

RUNTIME_LIBS        := $(LIB_RUNTIME) $(LIB_SUPERVISOR) $(LIB_WARPGRID)
DAEMON_LIBS_GROUP   := -Wl,--start-group $(LIB_DAEMON) $(LIB_VTERM) $(LIB_TUI) $(LIB_STORAGE) $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group
WATCHDOG_LIBS_GROUP := -Wl,--start-group $(LIB_WATCHDOG) $(LIB_SUPERVISOR) $(LIB_WARPGRID) $(LIB_CORE) -Wl,--end-group
ALL_LIBS_GROUP      := -Wl,--start-group $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE) -Wl,--end-group

TEST_NAMES_CORE := \
	test_b1_core \
	test_b2_compaction \
	test_b3_runtime \
	test_b4_tui \
	test_w1_spaces \
	test_w2_agentcenter \
	test_w3_collie \
	test_p1_platform \
	test_p2_profiles_providers \
	test_p3_insights \
	test_u1_catalog_discover \
	test_u2_providers_seamless \
	test_r1_clipboard_drop \
	test_r2_skills_context_mode \
	test_r3_bus_governance \
	test_m1_collie_mobile \
	test_a1_agenfk \
	test_v28_multimodal \
	test_v29_memory \
	test_v30_protocols \
	test_v31_vision_guard \
	test_e2e_harness \
	test_w3_native_providers \
	test_w3_zeroworry_hashline \
	test_f3b_security_sandbox \
	test_p0_cloud_http \
	test_p0_disk_tools \
	test_p1_mcp_runtime \
	test_p1_tls_pool \
	test_p2_lsp_client

TEST_NAMES_SPECIAL := \
	test_v45_wave3 \
	test_v45_wave2 \
	test_v45_wave1 \
	test_f1_daemon_detach \
	test_f2a_storage_shadowgit \
	test_f2b_warpgrid_vt \
	test_f3a_supervisor_suite2 \
	test_f3c_live_wiring_e2e \
	test_f4_watchdog_baseline \
	test_f5_ecosystem_gamification \
	test_w6_interactive_tools \
	test_w6_live_wiring \
	test_w7_dashboard \
	test_w7_collie_integration \
	test_p0_cli_session \
	test_p0_tui_clean \
	test_p0_e2e_disk_persistence \
	test_p1_search_pty_subagent \
	test_p1_multiline_tui \
	test_p2_sandbox_default \
	test_collie_compact_tui \
	test_collie_serve

TEST_NAMES := $(TEST_NAMES_CORE) $(TEST_NAMES_SPECIAL)

TEST_BINS := $(addprefix tests/,$(TEST_NAMES))
TEST_OBJS := $(patsubst %,$(OBJ_DIR)/tests/%.o,$(TEST_NAMES))
BENCH_BIN := tests/bench_tui_frame

ALL_DEPS := $(patsubst %.o,%.d,$(CORE_OBJS) $(TUI_OBJS) $(RUNTIME_OBJS) $(CLI_OBJS) $(DAEMON_LIB_OBJS) $(DAEMON_MAIN_OBJ) $(STORAGE_CPP_OBJS) $(WARPGRID_OBJS) $(VTERM_CPP_OBJS) $(SUPERVISOR_OBJS) $(WATCHDOG_LIB_OBJS) $(WATCHDOG_MAIN_OBJ) $(ECOSYSTEM_OBJS) $(DASH_OBJ) $(TEST_OBJS))

.PHONY: all libs test test-all test-v45-wave1 test-v45-wave2 test-v45-wave3 test-f1 test-w3 test-w4 test-w5 test-w6 test-w7 bench-tui clean \
        test-b1 test-b2 test-b3 test-b4 test-w1 test-w2 test-w3-collie \
        test-p1 test-p2 test-p3 test-u1 test-u2 test-r1 test-r2 test-r3 \
        test-m1 test-a1 test-v28 test-v29 test-v30 test-v31 test-e2e test-f1-daemon \
        test-w3-native test-w3-zeroworry test-f2a test-f2b \
        test-f3a test-f3b test-f3c test-f4 test-f5 test-w6-tools test-w6-wiring test-w7-dash test-w7-collie test-p0-cloud test-p0-disk-tools test-p0-cli test-p0-tui-clean test-p0-e2e test-p0 test-p1-mcp test-p1-tls test-p1-p1c test-p1-tui test-p1-sprint test-p2-sandbox test-p2-lsp test-p2-packaging test-p2-sprint test-collie-compact-tui test_collie_compact_tui test-collie-serve test_collie_serve

all: $(TARGET) $(DAEMON_TARGET) $(WATCHDOG_TARGET) $(COMPAT) $(DASH_ALL)

libs: $(LIB_CORE) $(LIB_TUI) $(LIB_RUNTIME) $(LIB_DAEMON) $(LIB_STORAGE) $(LIB_WARPGRID) $(LIB_VTERM) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM)

$(OBJ_DIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(SQLITE_OBJ): $(SQLITE_C_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(SQLITE_CFLAGS) -c $< -o $@

$(OBJ_DIR)/third_party/libvterm/src/%.o: third_party/libvterm/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(OPTFLAGS) $(LIBVTERM_CFLAGS) -c $< -o $@

$(OBJ_DIR)/src/tui/libvterm_backend.o: src/tui/libvterm_backend.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(LIBVTERM_INC) $(DEPFLAGS) -c $< -o $@

$(OBJ_DIR)/src/storage/%.o: src/storage/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Ithird_party/sqlite $(DEPFLAGS) -c $< -o $@

$(OBJ_DIR)/tests/test_f2a_storage_shadowgit.o: tests/test_f2a_storage_shadowgit.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Ithird_party/sqlite $(DEPFLAGS) -c $< -o $@

$(LIB_CORE): $(CORE_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_TUI): $(TUI_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_RUNTIME): $(RUNTIME_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_DAEMON): $(DAEMON_LIB_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_STORAGE): $(STORAGE_CPP_OBJS) $(SQLITE_OBJ)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_WARPGRID): $(WARPGRID_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_VTERM): $(LIBVTERM_C_OBJS) $(VTERM_CPP_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_SUPERVISOR): $(SUPERVISOR_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_WATCHDOG): $(WATCHDOG_LIB_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(LIB_ECOSYSTEM): $(ECOSYSTEM_OBJS)
	@mkdir -p $(LIB_DIR)
	rm -f $@ && $(AR) rcs $@ $^

$(TARGET): $(CLI_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $(CLI_OBJS) $(ALL_LIBS_GROUP) -o $@ $(STRIP) $(LDFLAGS)

$(DAEMON_TARGET): $(DAEMON_MAIN_OBJ) $(LIB_DAEMON) $(LIB_VTERM) $(LIB_TUI) $(LIB_STORAGE) $(RUNTIME_LIBS) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $(DAEMON_MAIN_OBJ) $(DAEMON_LIBS_GROUP) -o $@ $(STRIP) $(LDFLAGS)

$(WATCHDOG_TARGET): $(WATCHDOG_MAIN_OBJ) $(LIB_WATCHDOG) $(LIB_SUPERVISOR) $(LIB_WARPGRID) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $(WATCHDOG_MAIN_OBJ) $(WATCHDOG_LIBS_GROUP) -o $@ $(STRIP) $(LDFLAGS)

ifeq ($(HAS_GTK4),1)
$(DASH_OBJ): src/dash/mako_dash_gtk.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(GTK4_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(DASH_TARGET): $(DASH_OBJ) $(LIB_WARPGRID) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $(DASH_OBJ) -Wl,--start-group $(LIB_WARPGRID) $(LIB_CORE) -Wl,--end-group -o $@ $(STRIP) $(GTK4_LIBS) $(LDFLAGS)
else
.PHONY: $(DASH_TARGET)
$(DASH_TARGET):
	@echo "[mako-dash] Skipping optional native GTK4 dashboard (gtk4 not found via pkg-config). Use 'mako dashboard' TUI instead."
endif

$(COMPAT): $(TARGET)
	ln -sf $(TARGET) $@

# Standard core/runtime/TUI test binaries
$(addprefix tests/,$(TEST_NAMES_CORE)): tests/%: $(OBJ_DIR)/tests/%.o $(LIB_TUI) $(RUNTIME_LIBS) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(LIB_TUI) $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_f2a_storage_shadowgit: $(OBJ_DIR)/tests/test_f2a_storage_shadowgit.o $(LIB_STORAGE) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(LIB_STORAGE) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_f2b_warpgrid_vt: $(OBJ_DIR)/tests/test_f2b_warpgrid_vt.o $(LIB_WARPGRID) $(LIB_VTERM) $(LIB_TUI) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(LIB_WARPGRID) $(LIB_VTERM) $(LIB_TUI) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_f3a_supervisor_suite2: $(OBJ_DIR)/tests/test_f3a_supervisor_suite2.o $(LIB_SUPERVISOR) $(LIB_WARPGRID) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(LIB_SUPERVISOR) $(LIB_WARPGRID) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_v45_wave3: $(OBJ_DIR)/tests/test_v45_wave3.o $(RUNTIME_LIBS) $(LIB_STORAGE) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(RUNTIME_LIBS) $(LIB_STORAGE) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_v45_wave2: $(OBJ_DIR)/tests/test_v45_wave2.o $(RUNTIME_LIBS) $(LIB_STORAGE) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(RUNTIME_LIBS) $(LIB_STORAGE) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_v45_wave1: $(OBJ_DIR)/tests/test_v45_wave1.o $(LIB_ECOSYSTEM) $(LIB_DAEMON) $(LIB_VTERM) $(LIB_TUI) $(LIB_STORAGE) $(RUNTIME_LIBS) $(LIB_CORE) | $(TARGET) $(DAEMON_TARGET)
	$(CXX) $(CXXFLAGS) $< $(LIB_ECOSYSTEM) $(DAEMON_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_f1_daemon_detach: $(OBJ_DIR)/tests/test_f1_daemon_detach.o $(LIB_DAEMON) $(LIB_VTERM) $(LIB_TUI) $(LIB_STORAGE) $(RUNTIME_LIBS) $(LIB_CORE) | $(DAEMON_TARGET)
	$(CXX) $(CXXFLAGS) $< $(DAEMON_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_f3c_live_wiring_e2e: $(OBJ_DIR)/tests/test_f3c_live_wiring_e2e.o $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE) | $(TARGET) $(DAEMON_TARGET)
	$(CXX) $(CXXFLAGS) $< $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_f4_watchdog_baseline: $(OBJ_DIR)/tests/test_f4_watchdog_baseline.o $(LIB_WATCHDOG) $(LIB_SUPERVISOR) $(LIB_WARPGRID) $(LIB_CORE) | $(WATCHDOG_TARGET)
	$(CXX) $(CXXFLAGS) $< $(WATCHDOG_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_f5_ecosystem_gamification: $(OBJ_DIR)/tests/test_f5_ecosystem_gamification.o $(LIB_ECOSYSTEM) $(RUNTIME_LIBS) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(LIB_ECOSYSTEM) $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_w6_interactive_tools: $(OBJ_DIR)/tests/test_w6_interactive_tools.o $(RUNTIME_LIBS) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_w6_live_wiring: $(OBJ_DIR)/tests/test_w6_live_wiring.o $(CLI_LIB_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< $(CLI_LIB_OBJS) $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_w7_dashboard: $(OBJ_DIR)/tests/test_w7_dashboard.o $(OBJ_DIR)/src/cli/dashboard_tui.o $(LIB_WARPGRID) $(LIB_CORE) | $(TARGET) $(DASH_ALL)
	$(CXX) $(CXXFLAGS) $(OBJ_DIR)/tests/test_w7_dashboard.o $(OBJ_DIR)/src/cli/dashboard_tui.o -Wl,--start-group $(LIB_WARPGRID) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_w7_collie_integration: $(OBJ_DIR)/tests/test_w7_collie_integration.o $(CLI_LIB_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< $(CLI_LIB_OBJS) $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_p0_cli_session: $(OBJ_DIR)/tests/test_p0_cli_session.o $(CLI_LIB_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< $(CLI_LIB_OBJS) $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_p0_tui_clean: $(OBJ_DIR)/tests/test_p0_tui_clean.o $(CLI_LIB_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< $(CLI_LIB_OBJS) $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_p0_e2e_disk_persistence: $(OBJ_DIR)/tests/test_p0_e2e_disk_persistence.o $(RUNTIME_LIBS) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_p1_search_pty_subagent: $(OBJ_DIR)/tests/test_p1_search_pty_subagent.o $(LIB_DAEMON) $(LIB_VTERM) $(LIB_TUI) $(LIB_STORAGE) $(RUNTIME_LIBS) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< $(DAEMON_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_p1_multiline_tui: $(OBJ_DIR)/tests/test_p1_multiline_tui.o $(CLI_LIB_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE)
	$(CXX) $(CXXFLAGS) $< $(CLI_LIB_OBJS) $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

tests/test_p2_sandbox_default: $(OBJ_DIR)/tests/test_p2_sandbox_default.o $(RUNTIME_LIBS) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_collie_compact_tui: $(OBJ_DIR)/tests/test_collie_compact_tui.o $(LIB_TUI) $(RUNTIME_LIBS) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< -Wl,--start-group $(LIB_TUI) $(RUNTIME_LIBS) $(LIB_CORE) -Wl,--end-group -o $@ $(LDFLAGS)

tests/test_collie_serve: $(OBJ_DIR)/tests/test_collie_serve.o $(CLI_LIB_OBJS) $(LIB_TUI) $(LIB_VTERM) $(LIB_WARPGRID) $(LIB_STORAGE) $(LIB_DAEMON) $(LIB_SUPERVISOR) $(LIB_WATCHDOG) $(LIB_ECOSYSTEM) $(LIB_RUNTIME) $(LIB_CORE) | $(TARGET)
	$(CXX) $(CXXFLAGS) $< $(CLI_LIB_OBJS) $(ALL_LIBS_GROUP) -o $@ $(LDFLAGS)

# TUI 240x70 frame benchmark (always compiles screen+themes+bench at -O3 for true SLA measurement)
$(BENCH_BIN): tests/bench_tui_frame.cpp src/tui/screen.cpp src/tui/themes.cpp include/tui/screen.hpp include/tui/themes.hpp
	$(CXX) -O3 -std=c++20 -Iinclude -pthread -Wall -Wextra -Wno-unused-parameter -Wno-unused-function tests/bench_tui_frame.cpp src/tui/screen.cpp src/tui/themes.cpp -o $@ $(LDFLAGS)

test-b1: tests/test_b1_core
	./tests/test_b1_core
test-b2: tests/test_b2_compaction
	./tests/test_b2_compaction
test-b3: tests/test_b3_runtime
	./tests/test_b3_runtime
test-b4: tests/test_b4_tui
	./tests/test_b4_tui
test-w1: tests/test_w1_spaces
	./tests/test_w1_spaces
test-w2: tests/test_w2_agentcenter
	./tests/test_w2_agentcenter
test-w3-collie: tests/test_w3_collie
	./tests/test_w3_collie
test-p1: tests/test_p1_platform
	./tests/test_p1_platform
test-p2: tests/test_p2_profiles_providers
	./tests/test_p2_profiles_providers
test-p3: tests/test_p3_insights
	./tests/test_p3_insights
test-u1: tests/test_u1_catalog_discover
	./tests/test_u1_catalog_discover
test-u2: tests/test_u2_providers_seamless
	./tests/test_u2_providers_seamless
test-r1: tests/test_r1_clipboard_drop
	./tests/test_r1_clipboard_drop
test-r2: tests/test_r2_skills_context_mode
	./tests/test_r2_skills_context_mode
test-r3: tests/test_r3_bus_governance
	./tests/test_r3_bus_governance
test-m1: tests/test_m1_collie_mobile
	./tests/test_m1_collie_mobile
test-a1: tests/test_a1_agenfk
	./tests/test_a1_agenfk
test-v28: tests/test_v28_multimodal
	./tests/test_v28_multimodal
test-v29: tests/test_v29_memory
	./tests/test_v29_memory
test-v30: tests/test_v30_protocols
	./tests/test_v30_protocols
test-v31: tests/test_v31_vision_guard
	./tests/test_v31_vision_guard
test-e2e: tests/test_e2e_harness
	./tests/test_e2e_harness
test-f1-daemon: $(DAEMON_TARGET) tests/test_f1_daemon_detach
	./tests/test_f1_daemon_detach
bench-tui: $(BENCH_BIN)
	./$(BENCH_BIN)
test-w3-native: tests/test_w3_native_providers
	./tests/test_w3_native_providers
test-w3-zeroworry: tests/test_w3_zeroworry_hashline
	./tests/test_w3_zeroworry_hashline
test-f2a: tests/test_f2a_storage_shadowgit
	./tests/test_f2a_storage_shadowgit
test-f2b: tests/test_f2b_warpgrid_vt
	./tests/test_f2b_warpgrid_vt
test-f3a: tests/test_f3a_supervisor_suite2
	./tests/test_f3a_supervisor_suite2
test-f3b: tests/test_f3b_security_sandbox
	./tests/test_f3b_security_sandbox
test-f3c: $(TARGET) $(DAEMON_TARGET) tests/test_f3c_live_wiring_e2e
	./tests/test_f3c_live_wiring_e2e
test-f4: $(WATCHDOG_TARGET) tests/test_f4_watchdog_baseline
	./tests/test_f4_watchdog_baseline
test-f5: tests/test_f5_ecosystem_gamification
	./tests/test_f5_ecosystem_gamification
test-w6-tools: tests/test_w6_interactive_tools
	./tests/test_w6_interactive_tools
test-w6-wiring: tests/test_w6_live_wiring
	./tests/test_w6_live_wiring
test-w7-dash: $(TARGET) $(DASH_ALL) tests/test_w7_dashboard
	./tests/test_w7_dashboard
test-w7-collie: tests/test_w7_collie_integration
	./tests/test_w7_collie_integration
test-p0-cloud: tests/test_p0_cloud_http
	./tests/test_p0_cloud_http
test-p0-disk-tools: tests/test_p0_disk_tools
	./tests/test_p0_disk_tools
test-p0-cli: $(TARGET) tests/test_p0_cli_session
	./tests/test_p0_cli_session
test-p0-tui-clean: tests/test_p0_tui_clean
	./tests/test_p0_tui_clean
test-p0-e2e: $(TARGET) tests/test_p0_e2e_disk_persistence
	./tests/test_p0_e2e_disk_persistence
test-p0: test-p0-cloud test-p0-disk-tools test-p0-cli test-p0-tui-clean test-p0-e2e
test-p1-tls: tests/test_p1_tls_pool
	./tests/test_p1_tls_pool
test-p1-mcp: tests/test_p1_mcp_runtime
	./tests/test_p1_mcp_runtime
test-p1-p1c: tests/test_p1_search_pty_subagent
	./tests/test_p1_search_pty_subagent

test-p1-tui: tests/test_p1_multiline_tui
	./tests/test_p1_multiline_tui

test-collie-compact-tui test_collie_compact_tui: $(TARGET) tests/test_collie_compact_tui
	./tests/test_collie_compact_tui

test-collie-serve test_collie_serve: $(TARGET) tests/test_collie_serve
	./tests/test_collie_serve

test-p2-sandbox: $(TARGET) tests/test_p2_sandbox_default
	./tests/test_p2_sandbox_default
test-p2-lsp: tests/test_p2_lsp_client
	./tests/test_p2_lsp_client
test-p2-packaging: $(TARGET) $(DAEMON_TARGET) $(WATCHDOG_TARGET)
	bash tests/test_p2_packaging.sh
test-p2-sprint: test-p2-sandbox test-p2-lsp test-p2-packaging

test: test-b1 test-b2 test-b3 test-b4 test-w1 test-w2 test-w3-collie test-p1 test-p2 test-p3 test-u1 test-u2 test-r1 test-r2 test-r3 test-m1 test-a1 test-v28 test-v29 test-v30 test-v31 test-e2e

test-f1: test-f1-daemon bench-tui

test-w3: test-w3-native test-w3-zeroworry test-f2a test-f2b

test-w4: test-f3a test-f3b test-f3c

test-w5: test-f4 test-f5

test-w6: test-w6-tools test-w6-wiring

test-w7: test-w7-dash test-w7-collie

test-p1-sprint: test-p1-mcp test-p1-tls test-p1-p1c test-p1-tui

test-v45-wave1: tests/test_v45_wave1
	./tests/test_v45_wave1

test-v45-wave3: tests/test_v45_wave3
	./tests/test_v45_wave3

test-v45-wave2: tests/test_v45_wave2
	./tests/test_v45_wave2

test-all: test-v45-wave1 test-v45-wave2 test-v45-wave3 test test-f1 test-w3 test-w4 test-w5 test-w6 test-w7 test-p0 test-p1-sprint test-p2-sprint \
          test-collie-compact-tui test-collie-serve

clean:
	rm -rf build $(TARGET) $(DAEMON_TARGET) $(WATCHDOG_TARGET) $(DASH_TARGET) $(COMPAT) $(TEST_BINS) $(BENCH_BIN)

-include $(ALL_DEPS)
