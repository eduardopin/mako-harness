#!/usr/bin/env bash
# End-to-end verification test suite for P2 Packaging (WarpGrid + MAKO Suite 4.4.0).
#
# Verifies:
#   1. bash -n syntax check on packaging/build_suite_bundle.sh
#   2. Full Suite 4.4.0 bundle build from prebuilt release artifacts (+ optional WarpGrid bin)
#   3. Bundle verify_bundle.sh (SHA-256, live ldd 0 external deps, CLI --help/--version,
#      mako-qwen bash -n, Collie Trick check, JSON Schema Draft 2020-12 + 12 MiB budget)
#   4. Tarball + .tar.gz.sha256 integrity
#   5. install.sh --prefix installation, symlinks, file permissions, and Collie activation output
#   6. Headless-only (--no-dash) bundle packaging & verification
#   7. Negative tamper-detection test (verify_bundle.sh catches modified file)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILDER="${REPO_ROOT}/packaging/build_suite_bundle.sh"
SCHEMA="${REPO_ROOT}/packaging/suite-manifest.schema.json"

TEST_OUT="/tmp/mako_suite_440_test_$$"
INSTALL_PREFIX="/tmp/mako_suite_440_install_$$"
HEADLESS_OUT="/tmp/mako_suite_440_headless_$$"
NEG_OUT="/tmp/mako_suite_440_neg_$$"

cleanup() {
  rm -rf "${TEST_OUT}" "${INSTALL_PREFIX}" "${HEADLESS_OUT}" "${NEG_OUT}"
}
trap cleanup EXIT

PASS=0
FAIL=0

ok() {
  echo "[PASS] $1"
  PASS=$((PASS + 1))
}

fail() {
  echo "[FAIL] $1" >&2
  FAIL=$((FAIL + 1))
}

assert_file() {
  if [[ -f "$1" ]]; then
    ok "$2"
  else
    fail "$2 (missing file: $1)"
  fi
}

assert_exec() {
  if [[ -x "$1" ]]; then
    ok "$2"
  else
    fail "$2 (not executable: $1)"
  fi
}

assert_symlink() {
  local path="$1" expected="$2" desc="$3"
  if [[ -L "$path" && "$(readlink "$path")" == "$expected" ]]; then
    ok "$desc"
  else
    fail "$desc (path=$path expected_target=$expected actual=$(readlink "$path" 2>/dev/null || echo 'not-symlink'))"
  fi
}

echo "=== P2 Packaging Verification: WarpGrid + MAKO Suite 4.4.0 ==="

# 1. Syntax check on packaging/build_suite_bundle.sh
if [[ -x "${BUILDER}" ]] && bash -n "${BUILDER}"; then
  ok "packaging/build_suite_bundle.sh is executable and passes bash -n"
else
  fail "packaging/build_suite_bundle.sh missing, not executable, or syntax error"
fi

# 2. Build real Suite 4.4.0 bundle
mkdir -p "${NEG_OUT}"
MAKO_FOR_TEST="${REPO_ROOT}/mako"
MAKO_RAW_SIZE="$(stat -c%s "${MAKO_FOR_TEST}")"
if [[ "${MAKO_RAW_SIZE}" -gt 12582912 ]] && command -v strip >/dev/null 2>&1; then
  echo "[info] Detected unstripped BUILD=dev mako (${MAKO_RAW_SIZE} B); staging stripped copy for release-gate packaging tests"
  MAKO_FOR_TEST="${NEG_OUT}/mako_stripped_for_test"
  cp "${REPO_ROOT}/mako" "${MAKO_FOR_TEST}"
  strip -s "${MAKO_FOR_TEST}"
  chmod 0755 "${MAKO_FOR_TEST}"
fi

BUILD_ARGS=(
  --out-dir "${TEST_OUT}"
  --mako-dir "${REPO_ROOT}"
  --mako "${MAKO_FOR_TEST}"
  --no-build
)

WARPGRID_CANDIDATE="${WARPGRID_BIN:-${REPO_ROOT}/../warpgrid/warpgrid}"
HAS_WARPGRID=0
if [[ -f "${WARPGRID_CANDIDATE}" && -r "${WARPGRID_CANDIDATE}" ]]; then
  echo "[info] Detected WarpGrid binary at ${WARPGRID_CANDIDATE}; including in bundle"
  BUILD_ARGS+=(--warpgrid-bin "${WARPGRID_CANDIDATE}")
  HAS_WARPGRID=1
else
  echo "[info] Optional WarpGrid binary not found at ${WARPGRID_CANDIDATE}; building MAKO-only suite bundle"
fi

if "${BUILDER}" "${BUILD_ARGS[@]}"; then
  ok "build_suite_bundle.sh built Suite 4.4.0 bundle"
else
  fail "build_suite_bundle.sh exited non-zero"
  exit 1
fi

PLATFORM="$(uname -s | tr '[:upper:]' '[:lower:]')"
ARCH="$(uname -m)"
BUNDLE_NAME="warpgrid-mako-suite-4.4.0-${PLATFORM}-${ARCH}"
BUNDLE_DIR="${TEST_OUT}/${BUNDLE_NAME}"

# 3. Verify bundle layout & tarball
assert_exec "${BUNDLE_DIR}/bin/mako" "bundle bin/mako exists and is executable"
assert_symlink "${BUNDLE_DIR}/bin/cg-har" "mako" "bundle bin/cg-har -> mako symlink"
assert_symlink "${BUNDLE_DIR}/bin/warp-harness" "mako" "bundle bin/warp-harness -> mako symlink"
assert_exec "${BUNDLE_DIR}/bin/mako-daemon" "bundle bin/mako-daemon exists and is executable"
assert_exec "${BUNDLE_DIR}/bin/mako-watchdog" "bundle bin/mako-watchdog exists and is executable"
assert_exec "${BUNDLE_DIR}/bin/mako-qwen" "bundle bin/mako-qwen exists and is executable"
if [[ -f "${REPO_ROOT}/mako-dash" ]]; then
  assert_exec "${BUNDLE_DIR}/bin/mako-dash" "bundle optional bin/mako-dash auto-included and executable"
fi
if [[ "${HAS_WARPGRID}" -eq 1 ]]; then
  assert_exec "${BUNDLE_DIR}/bin/warpgrid" "bundle optional bin/warpgrid included and executable"
fi

for tf in trick.toml config.toml program.ts trick.ts AGENTS.md; do
  assert_file "${BUNDLE_DIR}/share/collie-trick/warpgrid-dash/${tf}" "bundle share/collie-trick/warpgrid-dash/${tf} present"
done

assert_file "${BUNDLE_DIR}/manifest.json" "bundle manifest.json present"
assert_symlink "${BUNDLE_DIR}/suite-manifest.json" "manifest.json" "bundle suite-manifest.json -> manifest.json symlink"
assert_file "${BUNDLE_DIR}/SHA256SUMS" "bundle SHA256SUMS present"
if grep -Eq '^[0-9a-f]{64}  verify_bundle\.sh$' "${BUNDLE_DIR}/SHA256SUMS"; then
  ok "SHA256SUMS covers verify_bundle.sh"
else
  fail "SHA256SUMS missing verify_bundle.sh entry"
fi
assert_exec "${BUNDLE_DIR}/install.sh" "bundle install.sh executable"
assert_exec "${BUNDLE_DIR}/verify_bundle.sh" "bundle verify_bundle.sh executable"

if (cd "${TEST_OUT}" && sha256sum -c "${BUNDLE_NAME}.tar.gz.sha256" >/dev/null); then
  ok "bundle tarball SHA-256 verified (${BUNDLE_NAME}.tar.gz)"
else
  fail "bundle tarball SHA-256 verification failed"
fi

# 4. Run verify_bundle.sh directly against repo packaging/suite-manifest.schema.json
if "${BUNDLE_DIR}/verify_bundle.sh" --schema "${SCHEMA}"; then
  ok "verify_bundle.sh passed all 7 gates against packaging/suite-manifest.schema.json"
else
  fail "verify_bundle.sh failed"
fi

# 5. Check manifest.json version & mako-dash optionality directly
if python3 - "${BUNDLE_DIR}/manifest.json" <<'PYEOF'
import json, sys
m = json.loads(open(sys.argv[1], encoding="utf-8").read())
assert m["suite_version"] == "4.4.0", f"suite_version={m['suite_version']}"
assert m["mako_version"] == "4.4.0", f"mako_version={m['mako_version']}"
bins = {b["name"]: b for b in m["binaries"]}
assert "mako" in bins and bins["mako"]["ldd_external_dep_count"] == 0
assert bins["mako"]["size_bytes"] <= 12 * 1024 * 1024
if "mako-dash" in bins:
    assert bins["mako-dash"]["optional"] is True
PYEOF
then
  ok "manifest.json metadata invariants verified (4.4.0, 0 ext ldd, <= 12 MiB, mako-dash optional)"
else
  fail "manifest.json metadata invariants failed"
fi

# 6. Test install.sh --prefix
INSTALL_OUT="$("${BUNDLE_DIR}/install.sh" --prefix "${INSTALL_PREFIX}")"
assert_exec "${INSTALL_PREFIX}/bin/mako" "installed bin/mako"
assert_symlink "${INSTALL_PREFIX}/bin/cg-har" "mako" "installed bin/cg-har -> mako"
assert_symlink "${INSTALL_PREFIX}/bin/warp-harness" "mako" "installed bin/warp-harness -> mako"
assert_exec "${INSTALL_PREFIX}/bin/mako-daemon" "installed bin/mako-daemon"
assert_exec "${INSTALL_PREFIX}/bin/mako-watchdog" "installed bin/mako-watchdog"
assert_exec "${INSTALL_PREFIX}/bin/mako-qwen" "installed bin/mako-qwen"
if [[ -f "${REPO_ROOT}/mako-dash" ]]; then
  assert_exec "${INSTALL_PREFIX}/bin/mako-dash" "installed optional bin/mako-dash"
fi
for tf in trick.toml config.toml program.ts trick.ts AGENTS.md; do
  assert_file "${INSTALL_PREFIX}/share/mako/collie-trick/warpgrid-dash/${tf}" "installed Collie Trick file ${tf}"
done
assert_file "${INSTALL_PREFIX}/share/mako/suite/manifest.json" "installed suite manifest.json"

if grep -Fq "collie trick add ${INSTALL_PREFIX}/share/mako/collie-trick/warpgrid-dash" <<<"${INSTALL_OUT}" \
  && grep -Fq "collie trick on warpgrid-dash" <<<"${INSTALL_OUT}" \
  && grep -Fq "collie tricks on" <<<"${INSTALL_OUT}"; then
  ok "install.sh prints exact Collie Trick activation commands"
else
  fail "install.sh missing Collie Trick activation commands"
fi

if "${INSTALL_PREFIX}/bin/mako" --help >/dev/null \
  && "${INSTALL_PREFIX}/bin/cg-har" --help >/dev/null \
  && "${INSTALL_PREFIX}/bin/mako-daemon" --help >/dev/null \
  && "${INSTALL_PREFIX}/bin/mako-watchdog" --help >/dev/null \
  && bash -n "${INSTALL_PREFIX}/bin/mako-qwen"; then
  ok "installed binaries, symlinks, and mako-qwen execute cleanly"
else
  fail "installed binaries/scripts execution check failed"
fi

# 7. Test headless-only (--no-dash --no-tarball) bundle build & verification
if "${BUILDER}" --out-dir "${HEADLESS_OUT}" --mako-dir "${REPO_ROOT}" --mako "${MAKO_FOR_TEST}" --no-build --no-dash --no-tarball >/dev/null \
  && [[ ! -e "${HEADLESS_OUT}/${BUNDLE_NAME}/bin/mako-dash" ]] \
  && "${HEADLESS_OUT}/${BUNDLE_NAME}/verify_bundle.sh" --schema "${SCHEMA}" >/dev/null; then
  ok "headless-only (--no-dash) bundle builds cleanly and passes verify_bundle.sh"
else
  fail "headless-only (--no-dash) bundle failed"
fi

# 8. Negative test: verify_bundle.sh detects tampered asset AND tampered verify_bundle.sh
echo "# tampered" >> "${HEADLESS_OUT}/${BUNDLE_NAME}/share/collie-trick/warpgrid-dash/config.toml"
if "${HEADLESS_OUT}/${BUNDLE_NAME}/verify_bundle.sh" --schema "${SCHEMA}" >/dev/null 2>&1; then
  fail "verify_bundle.sh failed to catch tampered config.toml"
else
  ok "verify_bundle.sh rejects tampered bundle (SHA-256 integrity enforced)"
fi

echo "# tampered verify script" >> "${HEADLESS_OUT}/${BUNDLE_NAME}/verify_bundle.sh"
if (cd "${HEADLESS_OUT}/${BUNDLE_NAME}" && sha256sum -c SHA256SUMS >/dev/null 2>&1); then
  fail "SHA256SUMS failed to catch tampered verify_bundle.sh"
else
  ok "SHA256SUMS rejects tampered verify_bundle.sh"
fi

# 9. Negative test (Codex H5): path traversal in --suite-version / --mako-version rejected before any FS op
mkdir -p "${NEG_OUT}/traversal_out"
if "${BUILDER}" --out-dir "${NEG_OUT}/traversal_out" --mako-dir "${REPO_ROOT}" --no-build --suite-version "../../../tmp/evil" >/dev/null 2>&1; then
  fail "builder accepted path-traversal --suite-version '../../../tmp/evil'"
elif [[ -z "$(ls -A "${NEG_OUT}/traversal_out")" && ! -e "/tmp/evil" ]]; then
  ok "builder rejects --suite-version '../../../tmp/evil' immediately before any filesystem operation"
else
  fail "builder left artifacts behind after rejecting traversal --suite-version"
fi

if "${BUILDER}" --out-dir "${NEG_OUT}/traversal_out" --mako-dir "${REPO_ROOT}" --no-build --mako-version "../bad" >/dev/null 2>&1; then
  fail "builder accepted non-SemVer --mako-version '../bad'"
else
  ok "builder rejects non-SemVer/traversal --mako-version '../bad'"
fi

if "${BUILDER}" --out-dir "${NEG_OUT}/traversal_out" --mako-dir "${REPO_ROOT}" --no-build --suite-version "4.4.0..1" >/dev/null 2>&1; then
  fail "builder accepted --suite-version containing '..'"
else
  ok "builder rejects --suite-version containing '..' ('4.4.0..1')"
fi

# 10. Negative test (Codex H6): oversized (>12 MiB) mako binary fails builder BEFORE creating any .tar.gz
mkdir -p "${NEG_OUT}/oversized_out"
FAKE_BIG_MAKO="${NEG_OUT}/mako_oversized"
cp "${MAKO_FOR_TEST}" "${FAKE_BIG_MAKO}"
truncate -s 13631488 "${FAKE_BIG_MAKO}" # 13 MiB > 12 MiB budget (real ELF header + valid ldd)
chmod 0755 "${FAKE_BIG_MAKO}"
if "${BUILDER}" --out-dir "${NEG_OUT}/oversized_out" --mako-dir "${REPO_ROOT}" --mako "${FAKE_BIG_MAKO}" --no-build --no-dash >/dev/null 2>&1; then
  fail "builder accepted oversized (>12 MiB) mako binary"
elif ! ls "${NEG_OUT}/oversized_out"/*.tar.gz >/dev/null 2>&1; then
  ok "builder rejects oversized (>12 MiB) mako binary BEFORE creating any .tar.gz"
else
  fail "builder created .tar.gz despite oversized mako binary"
fi

# 11. Negative test (Codex H6): non-ELF fake mako binary fails ELF/ldd gate BEFORE creating any .tar.gz
mkdir -p "${NEG_OUT}/nonelf_out"
FAKE_NONELF_MAKO="${NEG_OUT}/mako_nonelf"
printf '#!/usr/bin/env bash\necho "mako v4.4 --no-sandbox dashboard"\n' > "${FAKE_NONELF_MAKO}"
chmod 0755 "${FAKE_NONELF_MAKO}"
if "${BUILDER}" --out-dir "${NEG_OUT}/nonelf_out" --mako-dir "${REPO_ROOT}" --mako "${FAKE_NONELF_MAKO}" --no-build --no-dash >/dev/null 2>&1; then
  fail "builder accepted non-ELF fake mako script as 0 external ldd deps"
elif ! ls "${NEG_OUT}/nonelf_out"/*.tar.gz >/dev/null 2>&1; then
  ok "builder rejects non-ELF fake mako binary BEFORE creating any .tar.gz"
else
  fail "builder created .tar.gz despite non-ELF fake mako binary"
fi

# 12. Negative test: tightened suite-manifest.schema.json rejects traversal relpath & missing required fields
if python3 - "${SCHEMA}" "${BUNDLE_DIR}/manifest.json" <<'PYEOF'
import copy, json, sys
import jsonschema

schema = json.loads(open(sys.argv[1], encoding="utf-8").read())
valid = json.loads(open(sys.argv[2], encoding="utf-8").read())
jsonschema.validate(instance=valid, schema=schema)

# 12a: missing required top-level fields must fail
for req_field in ("mako_version", "budgets", "symlinks", "scripts", "assets"):
    bad = copy.deepcopy(valid)
    del bad[req_field]
    try:
        jsonschema.validate(instance=bad, schema=schema)
        raise AssertionError(f"Schema should reject missing {req_field}")
    except jsonschema.ValidationError:
        pass

# 12b: binaries missing 'mako' entry must fail contains check
bad_no_mako = copy.deepcopy(valid)
bad_no_mako["binaries"] = [b for b in bad_no_mako["binaries"] if b["name"] != "mako"]
if len(bad_no_mako["binaries"]) < 2:
    bad_no_mako["binaries"].append(copy.deepcopy(bad_no_mako["binaries"][0]))
try:
    jsonschema.validate(instance=bad_no_mako, schema=schema)
    raise AssertionError("Schema should reject binaries without 'mako'")
except jsonschema.ValidationError:
    pass

# 12c: '..' traversal in asset relpath must fail
bad_rel = copy.deepcopy(valid)
bad_rel["assets"][0]["relpath"] = "share/../../etc/passwd"
try:
    jsonschema.validate(instance=bad_rel, schema=schema)
    raise AssertionError("Schema should reject '..' traversal in assets[].relpath")
except jsonschema.ValidationError:
    pass
PYEOF
then
  ok "suite-manifest.schema.json rejects missing required fields, missing mako binary, and '..' traversal"
else
  fail "suite-manifest.schema.json negative schema checks failed"
fi

echo ""
echo "=== P2 Packaging Test Summary: PASS=${PASS} FAIL=${FAIL} ==="
if [[ "${FAIL}" -ne 0 ]]; then
  exit 1
fi
