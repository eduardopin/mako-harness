# Security policy

## Supported versions and reporting

MAKO 4.4+ receives security fixes. Report suspected vulnerabilities privately to
[eduardo.pin@gmail.com](mailto:eduardo.pin@gmail.com). Include the MAKO version,
operating system, kernel version, sandbox settings, steps to reproduce and
expected impact. Remove credentials and private workspace data from logs.

## Kernel boundary

On Linux, child process confinement is MAKO's primary security boundary.
[Landlock](https://docs.kernel.org/userspace-api/landlock.html) restricts
filesystem access and [Seccomp-BPF](https://docs.kernel.org/userspace-api/seccomp_filter.html)
filters system calls. Non-Linux platforms currently do not enforce kernel
sandboxing. Disabling the sandbox or running with an unsupported-kernel fallback
reduces protection. Check startup warnings before running untrusted workloads.

## Defense in depth

The unified lexical classifier in [shell_safety.cpp](src/runtime/shell_safety.cpp)
flags shell commands that require approval. Headless AUTO mode fails closed
for dangerous commands. Without an interactive approver, MAKO blocks the
command before execution and returns `exit=3` in the tool result.

The shell classifier cannot serve as a standalone sandbox. Interpreters,
scripts and workspace `.git` hooks can execute code beyond what the command
line reveals. Their access remains bounded by the active Landlock rules,
system call filters and operating system permissions.
