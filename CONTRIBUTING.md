# Contributing to MAKO Harness

Thank you for your interest in improving **MAKO Harness**.

## License and Contributor License Agreement (CLA)

MAKO Harness is distributed under the **Elastic License 2.0 (ELv2)** (see [LICENSE](./LICENSE)). It is **source-available** software: you may use, study, modify, and self-host MAKO freely for personal and internal business workflows, while commercial resale, sublicensing, or offering MAKO as a managed/hosted competing service is prohibited without a separate commercial agreement.

By submitting a pull request, patch, or other contribution to this repository, you agree to the following Contributor License Agreement:

1. **Original work:** You represent that your contribution is your original work (or that you hold all rights required to submit it) and does not infringe third-party intellectual property.
2. **Perpetual license & relicensing grant:** You grant Eduardo Pin (the copyright holder and maintainer of MAKO Harness) a perpetual, worldwide, non-exclusive, royalty-free, irrevocable copyright and patent license to reproduce, prepare derivative works of, publicly display, publicly perform, sublicense, distribute, and **relicense** your contribution under the Elastic License 2.0 or any other open-source, source-available, or commercial license chosen by the maintainer for future versions.
3. **Attribution:** Your authorship remains recorded in Git commit history.

## Development Workflow

1. Fork `eduardopin/mako-harness` and create a focused branch from `main`.
2. Build and run the relevant unit suites locally:
   ```bash
   make -j2 mako tests/test_b4_tui tests/test_p0_disk_tools tests/test_f3a_supervisor_suite2
   ./tests/test_b4_tui
   ./tests/test_p0_disk_tools
   ./tests/test_f3a_supervisor_suite2
   ```
3. Keep PRs small, include deterministic tests for behavioral changes, and avoid introducing external Node.js or Python runtime dependencies into the core C++20 binary.

## Security Reports

If you discover a security vulnerability (sandbox escape, command injection, credential leak, or symlink traversal), please open a private GitHub Security Advisory instead of a public issue.
