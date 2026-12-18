CXX        ?= g++
CXXFLAGS   := -O3 -std=c++20 -I../../include -I. -Wall -Wextra -Wno-unused-parameter
TUI_SRCS   := ../../src/tui/screen.cpp ../../src/tui/themes.cpp
TUI_HDRS   := ../../include/tui/screen.hpp ../../include/tui/themes.hpp ../../include/tui/vt_backend.hpp
LIBVTERM_DIR ?= /tmp/vt_spike_src/libvterm
OUT_DIR    ?= /tmp/vt_spike_bin

.PHONY: all bench-simple bench-libvterm size-delta clean

all: bench-simple

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(OUT_DIR)/bench_vt_simple: bench_vt.cpp vtcap_corpus.hpp simple_vt_backend.hpp $(TUI_HDRS) $(TUI_SRCS) | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) bench_vt.cpp $(TUI_SRCS) -o $@ -s

$(OUT_DIR)/bench_vt_libvterm: bench_vt.cpp vtcap_corpus.hpp simple_vt_backend.hpp libvterm_backend.hpp $(TUI_HDRS) $(TUI_SRCS) $(LIBVTERM_DIR)/build/libvterm.a | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -DMAKO_WITH_LIBVTERM -I$(LIBVTERM_DIR)/include bench_vt.cpp $(TUI_SRCS) $(LIBVTERM_DIR)/build/libvterm.a -o $@ -s

$(LIBVTERM_DIR)/build/libvterm.a:
	bash ./fetch_libvterm.sh $(LIBVTERM_DIR)

bench-simple: $(OUT_DIR)/bench_vt_simple
	$(OUT_DIR)/bench_vt_simple

bench-libvterm: $(OUT_DIR)/bench_vt_libvterm
	$(OUT_DIR)/bench_vt_libvterm
	@echo "--- ldd $(OUT_DIR)/bench_vt_libvterm ---"
	ldd $(OUT_DIR)/bench_vt_libvterm

size-delta: $(OUT_DIR)/bench_vt_simple $(OUT_DIR)/bench_vt_libvterm
	@S1=$$(stat -c%s $(OUT_DIR)/bench_vt_simple); \
	 S2=$$(stat -c%s $(OUT_DIR)/bench_vt_libvterm); \
	 DIFF=$$((S2 - S1)); \
	 echo "bench_vt_simple (stripped):   $$S1 bytes ($$((S1 / 1024)) KB)"; \
	 echo "bench_vt_libvterm (stripped): $$S2 bytes ($$((S2 / 1024)) KB)"; \
	 echo "Static binary delta:          +$$DIFF bytes (+$$((DIFF / 1024)) KB)"

clean:
	rm -rf $(OUT_DIR)
