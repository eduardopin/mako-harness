# MAKO Harness v4 — Runtime & CLI translation units
# Entrypoint: src/cli/main.cpp (replaces legacy monolithic src/main.cpp)

RUNTIME_SRCS := $(sort $(wildcard src/runtime/*.cpp))
CLI_SRCS     := $(sort $(wildcard src/cli/*.cpp))
