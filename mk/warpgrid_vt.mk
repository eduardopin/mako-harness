# MAKO Harness v4 — Track F2B: WarpGrid v1 Client + Vendored Static libvterm 0.3.3

LIBVTERM_C_SRCS := $(sort $(wildcard third_party/libvterm/src/*.c))
WARPGRID_SRCS   := $(sort $(wildcard src/warpgrid/*.cpp))
VTERM_CPP_SRCS  := src/tui/libvterm_backend.cpp

LIBVTERM_INC    := -Ithird_party/libvterm/include
LIBVTERM_CFLAGS := -std=c99 $(LIBVTERM_INC) \
                   -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers \
                   -Wno-implicit-fallthrough -Wno-empty-body -Wno-old-style-declaration \
                   -Wno-maybe-uninitialized
