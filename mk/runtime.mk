# MAKO Harness v4 — Runtime & CLI translation units
# Entrypoint: src/cli/main.cpp (replaces legacy monolithic src/main.cpp)

# Comparison runs AgentEngine, so link it with the runtime rather than creating a core cycle.
GOVERNANCE_SRCS := src/runtime/policy_rules.cpp src/runtime/goal_runner.cpp
RESILIENCE_SRCS := src/runtime/provider_failover.cpp src/runtime/speculative_reads.cpp
RUNTIME_SRCS := $(sort $(wildcard src/runtime/*.cpp) $(GOVERNANCE_SRCS) $(RESILIENCE_SRCS)) src/core/harness_compare.cpp
CLI_SRCS     := $(sort $(wildcard src/cli/*.cpp))
