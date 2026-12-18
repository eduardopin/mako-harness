#!/usr/bin/env bash
# WarpGrid + MAKO Suite Joint Bundle Packager (v4.4.0)
#
# Packages MAKO Harness v4.4 production artifacts (mako + cg-har/warp-harness
# symlinks, mako-daemon, mako-watchdog, optional mako-dash GTK4 GUI, mako-qwen
# launcher, warpgrid-dash Collie Trick, and optional warpgrid binary) into a
# self-contained directory + tarball with:
#   - manifest.json (+ suite-manifest.json symlink)
#   - suite-manifest.schema.json
#   - SHA256SUMS
#   - install.sh
#   - verify_bundle.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SCHEMA_SRC="${SCRIPT_DIR}/suite-manifest.schema.json"

OUT_DIR="/tmp/mako_bundle_test"
SUITE_VERSION="4.4.0"
MAKO_VERSION="4.4.0"
MAKO_DIR="${REPO_ROOT}"
MAKO_BIN=""
DAEMON_BIN=""
WATCHDOG_BIN=""
DASH_BIN=""
NO_DASH=0
MAKO_QWEN_SRC=""
COLLIE_TRICK_DIR=""
WARPGRID_BIN="${WARPGRID_BIN:-}"
NO_BUILD=0
CREATE_TARBALL=1

usage() {
  cat <<EOF
Usage: $0 [options]

Options:
  --out-dir <dir>         Output directory for bundle & tarball (default: /tmp/mako_bundle_test)
  --suite-version <ver>   Suite version string in manifest.json (default: 4.4.0)
  --mako-version <ver>    MAKO version string in manifest.json (default: 4.4.0)
  --mako-dir <dir>        MAKO source/build root directory (default: repo root)
  --mako <bin>            Use prebuilt mako binary (read-only copy)
  --mako-daemon <bin>     Use prebuilt mako-daemon binary (read-only copy)
  --watchdog <bin>        Optional mako-watchdog binary override (alias: --mako-watchdog)
  --dash <bin>            Optional mako-dash GTK4 binary override (alias: --mako-dash)
  --no-dash               Omit mako-dash even if present (headless-only bundle)
  --mako-qwen <script>    Override scripts/mako-qwen launcher path
  --collie-trick <dir>    Override collie-trick/warpgrid-dash directory path
  --warpgrid-bin <bin>    Optional warpgrid binary to include (alias: --warpgrid)
  --no-build              Skip 'make BUILD=release' even if binaries are missing
  --no-tarball            Do not create .tar.gz archive
  -h, --help              Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --out-dir)
      OUT_DIR="$2"
      shift 2
      ;;
    --suite-version)
      SUITE_VERSION="$2"
      shift 2
      ;;
    --mako-version)
      MAKO_VERSION="$2"
      shift 2
      ;;
    --mako-dir)
      MAKO_DIR="$2"
      shift 2
      ;;
    --mako)
      MAKO_BIN="$2"
      shift 2
      ;;
    --mako-daemon)
      DAEMON_BIN="$2"
      shift 2
      ;;
    --watchdog|--mako-watchdog)
      WATCHDOG_BIN="$2"
      shift 2
      ;;
    --dash|--mako-dash)
      DASH_BIN="$2"
      shift 2
      ;;
    --no-dash)
      NO_DASH=1
      shift
      ;;
    --mako-qwen)
      MAKO_QWEN_SRC="$2"
      shift 2
      ;;
    --collie-trick)
      COLLIE_TRICK_DIR="$2"
      shift 2
      ;;
    --warpgrid|--warpgrid-bin)
      WARPGRID_BIN="$2"
      shift 2
      ;;
    --no-build)
      NO_BUILD=1
      shift
      ;;
    --no-tarball)
      CREATE_TARBALL=0
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

validate_semver() {
  local flag="$1" val="$2"
  if [[ -z "${val}" || "${val}" == *".."* || "${val}" == *"/"* || "${val}" == *" "* ]]; then
    echo "ERROR: invalid ${flag} '${val}' (must match strict SemVer ^[0-9]+\\.[0-9]+\\.[0-9]+([.-][0-9A-Za-z.-]+)?\$ without traversal)" >&2
    exit 2
  fi
  if ! [[ "${val}" =~ ^[0-9]+\.[0-9]+\.[0-9]+([.-][0-9A-Za-z.-]+)?$ ]]; then
    echo "ERROR: invalid ${flag} '${val}' (must match strict SemVer ^[0-9]+\\.[0-9]+\\.[0-9]+([.-][0-9A-Za-z.-]+)?\$)" >&2
    exit 2
  fi
}

validate_semver "--suite-version" "${SUITE_VERSION}"
validate_semver "--mako-version" "${MAKO_VERSION}"

if [[ -z "${OUT_DIR}" ]]; then
  echo "ERROR: --out-dir must not be empty" >&2
  exit 2
fi

for tool in python3 sha256sum stat ldd readlink realpath install tar bash; do
  if ! command -v "${tool}" >/dev/null 2>&1; then
    echo "ERROR: required tool not found: ${tool}" >&2
    exit 1
  fi
done

if [[ ! -d "${MAKO_DIR}" ]]; then
  echo "ERROR: --mako-dir does not exist: ${MAKO_DIR}" >&2
  exit 1
fi
MAKO_DIR="$(cd "${MAKO_DIR}" && pwd)"

if [[ ! -f "${SCHEMA_SRC}" ]]; then
  echo "ERROR: schema file missing: ${SCHEMA_SRC}" >&2
  exit 1
fi

# Build release binaries only if missing and --no-build was not requested.
NEED_BUILD=0
if [[ -z "${MAKO_BIN}" && ! -x "${MAKO_DIR}/mako" ]]; then
  NEED_BUILD=1
fi
if [[ -z "${DAEMON_BIN}" && ! -x "${MAKO_DIR}/mako-daemon" ]]; then
  NEED_BUILD=1
fi
if [[ "${NO_BUILD}" -eq 0 && "${NEED_BUILD}" -eq 1 ]]; then
  echo "[bundle] Building MAKO v${MAKO_VERSION} release binaries (BUILD=release, -O3 -s)..."
  make -C "${MAKO_DIR}" -j"$(nproc)" BUILD=release mako mako-daemon mako-watchdog
fi

MAKO_BIN="${MAKO_BIN:-${MAKO_DIR}/mako}"
DAEMON_BIN="${DAEMON_BIN:-${MAKO_DIR}/mako-daemon}"

if [[ -z "${WATCHDOG_BIN}" && -f "${MAKO_DIR}/mako-watchdog" ]]; then
  WATCHDOG_BIN="${MAKO_DIR}/mako-watchdog"
fi

if [[ "${NO_DASH}" -eq 0 && -z "${DASH_BIN}" && -f "${MAKO_DIR}/mako-dash" ]]; then
  DASH_BIN="${MAKO_DIR}/mako-dash"
fi
if [[ "${NO_DASH}" -eq 1 ]]; then
  DASH_BIN=""
fi

MAKO_QWEN_SRC="${MAKO_QWEN_SRC:-${MAKO_DIR}/scripts/mako-qwen}"
COLLIE_TRICK_DIR="${COLLIE_TRICK_DIR:-${MAKO_DIR}/collie-trick/warpgrid-dash}"

for req in "${MAKO_BIN}" "${DAEMON_BIN}"; do
  if [[ ! -f "${req}" || ! -r "${req}" ]]; then
    echo "ERROR: required binary missing or unreadable: ${req}" >&2
    exit 1
  fi
done

if [[ -n "${WATCHDOG_BIN}" && ( ! -f "${WATCHDOG_BIN}" || ! -r "${WATCHDOG_BIN}" ) ]]; then
  echo "ERROR: --watchdog binary missing or unreadable: ${WATCHDOG_BIN}" >&2
  exit 1
fi

if [[ -n "${DASH_BIN}" && ( ! -f "${DASH_BIN}" || ! -r "${DASH_BIN}" ) ]]; then
  echo "ERROR: --dash binary missing or unreadable: ${DASH_BIN}" >&2
  exit 1
fi

if [[ -n "${WARPGRID_BIN}" && ( ! -f "${WARPGRID_BIN}" || ! -r "${WARPGRID_BIN}" ) ]]; then
  echo "ERROR: --warpgrid-bin binary missing or unreadable: ${WARPGRID_BIN}" >&2
  exit 1
fi

if [[ ! -f "${MAKO_QWEN_SRC}" || ! -r "${MAKO_QWEN_SRC}" ]]; then
  echo "ERROR: mako-qwen script missing or unreadable: ${MAKO_QWEN_SRC}" >&2
  exit 1
fi

TRICK_FILES=("trick.toml" "config.toml" "program.ts" "trick.ts" "AGENTS.md")
for tf in "${TRICK_FILES[@]}"; do
  if [[ ! -f "${COLLIE_TRICK_DIR}/${tf}" || ! -r "${COLLIE_TRICK_DIR}/${tf}" ]]; then
    echo "ERROR: Collie trick file missing or unreadable: ${COLLIE_TRICK_DIR}/${tf}" >&2
    exit 1
  fi
done

PLATFORM="$(uname -s | tr '[:upper:]' '[:lower:]')"
ARCH="$(uname -m)"
BUNDLE_NAME="warpgrid-mako-suite-${SUITE_VERSION}-${PLATFORM}-${ARCH}"
if [[ "${BUNDLE_NAME}" == *"/"* || "${BUNDLE_NAME}" == *".."* ]]; then
  echo "ERROR: unsafe bundle name: ${BUNDLE_NAME}" >&2
  exit 1
fi
BUNDLE_DIR="${OUT_DIR}/${BUNDLE_NAME}"

OUT_REAL="$(realpath -m "${OUT_DIR}")"
BUNDLE_REAL="$(realpath -m "${BUNDLE_DIR}")"
if [[ -z "${OUT_REAL}" || -z "${BUNDLE_REAL}" || "${BUNDLE_REAL}" == "/" || "$(dirname "${BUNDLE_REAL}")" != "${OUT_REAL}" ]]; then
  echo "ERROR: refusing unsafe bundle directory outside --out-dir (OUT_REAL=${OUT_REAL}, BUNDLE_REAL=${BUNDLE_REAL})" >&2
  exit 1
fi
BUNDLE_DIR="${BUNDLE_REAL}"

rm -rf "${BUNDLE_DIR}"
mkdir -p "${BUNDLE_DIR}/bin" "${BUNDLE_DIR}/share/collie-trick/warpgrid-dash"

# Strictly read-only copy of resolved source binaries into bundle/bin/
install -m 0755 "$(readlink -f "${MAKO_BIN}")" "${BUNDLE_DIR}/bin/mako"
ln -sfn mako "${BUNDLE_DIR}/bin/cg-har"
ln -sfn mako "${BUNDLE_DIR}/bin/warp-harness"

install -m 0755 "$(readlink -f "${DAEMON_BIN}")" "${BUNDLE_DIR}/bin/mako-daemon"

if [[ -n "${WATCHDOG_BIN}" ]]; then
  install -m 0755 "$(readlink -f "${WATCHDOG_BIN}")" "${BUNDLE_DIR}/bin/mako-watchdog"
fi

if [[ -n "${DASH_BIN}" ]]; then
  install -m 0755 "$(readlink -f "${DASH_BIN}")" "${BUNDLE_DIR}/bin/mako-dash"
fi

install -m 0755 "$(readlink -f "${MAKO_QWEN_SRC}")" "${BUNDLE_DIR}/bin/mako-qwen"

if [[ -n "${WARPGRID_BIN}" ]]; then
  install -m 0755 "$(readlink -f "${WARPGRID_BIN}")" "${BUNDLE_DIR}/bin/warpgrid"
fi

for tf in "${TRICK_FILES[@]}"; do
  install -m 0644 "$(readlink -f "${COLLIE_TRICK_DIR}/${tf}")" "${BUNDLE_DIR}/share/collie-trick/warpgrid-dash/${tf}"
done

install -m 0644 "${SCHEMA_SRC}" "${BUNDLE_DIR}/suite-manifest.schema.json"

GIT_COMMIT="unknown"
if git -C "${MAKO_DIR}" rev-parse --short HEAD >/dev/null 2>&1; then
  GIT_COMMIT="$(git -C "${MAKO_DIR}" rev-parse --short HEAD)"
elif git -C "${REPO_ROOT}" rev-parse --short HEAD >/dev/null 2>&1; then
  GIT_COMMIT="$(git -C "${REPO_ROOT}" rev-parse --short HEAD)"
fi

# Generate install.sh before SHA256SUMS so install.sh is integrity-covered as well.
cat > "${BUNDLE_DIR}/install.sh" <<'INSTALL_EOF'
#!/usr/bin/env bash
# Installer for WarpGrid + MAKO Suite Bundle (v4.4.0)

set -euo pipefail

BUNDLE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [[ -n "${PREFIX:-}" ]]; then
  INSTALL_PREFIX="${PREFIX}"
elif [[ "${EUID:-$(id -u)}" -eq 0 ]]; then
  INSTALL_PREFIX="/usr/local"
else
  INSTALL_PREFIX="${HOME}/.local"
fi
DRY_RUN=0

usage() {
  cat <<EOF
Usage: $0 [--prefix <dir>] [--dry-run] [-h|--help]

Installs WarpGrid + MAKO Suite binaries, symlinks, launcher, and Collie Trick:
  - \${PREFIX}/bin/mako (plus compatibility symlinks cg-har, warp-harness)
  - \${PREFIX}/bin/mako-daemon
  - \${PREFIX}/bin/mako-watchdog (when bundled)
  - \${PREFIX}/bin/mako-dash (optional GTK4 dashboard, when bundled)
  - \${PREFIX}/bin/mako-qwen
  - \${PREFIX}/bin/warpgrid (when bundled)
  - \${PREFIX}/share/mako/collie-trick/warpgrid-dash/

Options:
  --prefix <dir>   Target installation prefix (default: /usr/local for root, ~/.local for user)
  --dry-run        Print planned actions without writing files
  -h, --help       Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)
      INSTALL_PREFIX="$2"
      shift 2
      ;;
    --prefix=*)
      INSTALL_PREFIX="${1#*=}"
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '[dry-run] %q' "$1"
    shift
    for arg in "$@"; do
      printf ' %q' "$arg"
    done
    printf '\n'
  else
    "$@"
  fi
}

BIN_DST="${INSTALL_PREFIX}/bin"
TRICK_DST="${INSTALL_PREFIX}/share/mako/collie-trick/warpgrid-dash"
META_DST="${INSTALL_PREFIX}/share/mako/suite"

echo "[install] Installing WarpGrid + MAKO Suite into: ${INSTALL_PREFIX}"
run_cmd mkdir -p "${BIN_DST}" "${TRICK_DST}" "${META_DST}"

for bin_name in mako mako-daemon mako-watchdog mako-dash mako-qwen warpgrid; do
  if [[ -f "${BUNDLE_DIR}/bin/${bin_name}" ]]; then
    run_cmd install -m 0755 "${BUNDLE_DIR}/bin/${bin_name}" "${BIN_DST}/${bin_name}"
    echo "  [OK] Installed ${BIN_DST}/${bin_name}"
  elif [[ "${bin_name}" == "mako-dash" ]]; then
    echo "  [INFO] Optional bin/mako-dash not present in this headless bundle (skipped)"
  elif [[ "${bin_name}" == "warpgrid" ]]; then
    echo "  [INFO] Optional bin/warpgrid not present in this bundle (skipped)"
  fi
done

for sym_name in cg-har warp-harness; do
  run_cmd ln -sfn mako "${BIN_DST}/${sym_name}"
  echo "  [OK] Symlinked ${BIN_DST}/${sym_name} -> mako"
done

if [[ -d "${BUNDLE_DIR}/share/collie-trick/warpgrid-dash" ]]; then
  for tf in trick.toml config.toml program.ts trick.ts AGENTS.md; do
    if [[ -f "${BUNDLE_DIR}/share/collie-trick/warpgrid-dash/${tf}" ]]; then
      run_cmd install -m 0644 "${BUNDLE_DIR}/share/collie-trick/warpgrid-dash/${tf}" "${TRICK_DST}/${tf}"
    fi
  done
  echo "  [OK] Installed Collie Trick into ${TRICK_DST}"
fi

for meta_file in manifest.json suite-manifest.schema.json; do
  if [[ -f "${BUNDLE_DIR}/${meta_file}" ]]; then
    run_cmd install -m 0644 "${BUNDLE_DIR}/${meta_file}" "${META_DST}/${meta_file}"
  fi
done

echo ""
echo "[install] Installation complete!"
echo ""
echo "Ensure ${BIN_DST} is on your PATH, then test with:"
echo "  ${BIN_DST}/mako --help"
echo ""
echo "To activate the WarpGrid + MAKO Collie Trick (operator action):"
echo "  collie trick check --run ${TRICK_DST}"
echo "  collie trick add ${TRICK_DST}"
echo "  collie trick on warpgrid-dash"
echo "  collie tricks on"
INSTALL_EOF
chmod 0755 "${BUNDLE_DIR}/install.sh"

# Generate verify_bundle.sh BEFORE SHA256SUMS so verify_bundle.sh itself is integrity-covered.
cat > "${BUNDLE_DIR}/verify_bundle.sh" <<VERIFY_HEADER_EOF
#!/usr/bin/env bash
# Self-verification script for a WarpGrid + MAKO Suite Bundle (v${SUITE_VERSION}).
# Checks:
#   1. Every SHA-256 checksum in manifest.json and SHA256SUMS (including verify_bundle.sh) matches
#   2. Live 'ldd bin/mako' (with ELF magic & rc==0 check) has ZERO external .so dependencies
#   3. 'bin/mako --help' exits 0 and prints 'mako v4.4', '--no-sandbox', and 'dashboard'
#   4. 'bin/mako-daemon --help' and 'bin/mako-watchdog --help' exit 0
#   5. If 'bin/mako-dash' is present, 'bin/mako-dash --version' exits 0
#   6. 'bin/mako-qwen' passes 'bash -n', Collie Trick files exist, and 'collie trick check' passes (if installed)
#   7. 'manifest.json' validates against suite-manifest.schema.json (version ${SUITE_VERSION}, mako <= 12 MiB)

set -euo pipefail

BUNDLE_DIR="\$(cd "\$(dirname "\${BASH_SOURCE[0]}")" && pwd)"
EXPECTED_SUITE_VERSION="${SUITE_VERSION}"
EXPECTED_MAKO_VERSION="${MAKO_VERSION}"
SCHEMA="\${BUNDLE_DIR}/suite-manifest.schema.json"
VERIFY_HEADER_EOF

cat >> "${BUNDLE_DIR}/verify_bundle.sh" <<'VERIFY_BODY_EOF'

while [[ $# -gt 0 ]]; do
  case "$1" in
    --schema)
      SCHEMA="$2"
      shift 2
      ;;
    -h|--help)
      echo "Usage: $0 [--schema <path/to/suite-manifest.schema.json>]"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

MANIFEST="${BUNDLE_DIR}/manifest.json"
if [[ ! -f "${MANIFEST}" && -f "${BUNDLE_DIR}/suite-manifest.json" ]]; then
  MANIFEST="${BUNDLE_DIR}/suite-manifest.json"
fi
SUMS="${BUNDLE_DIR}/SHA256SUMS"

if [[ ! -f "${MANIFEST}" ]]; then
  echo "[FAIL] Missing manifest.json in ${BUNDLE_DIR}" >&2
  exit 1
fi

if [[ ! -f "${SCHEMA}" ]]; then
  echo "[FAIL] Missing suite-manifest.schema.json at ${SCHEMA}" >&2
  exit 1
fi

echo "[verify] Gate 1 & 7: Checking manifest.json schema, version, budgets, symlinks, and SHA-256 digests..."
python3 - "${BUNDLE_DIR}" "${MANIFEST}" "${SCHEMA}" "${EXPECTED_SUITE_VERSION}" "${EXPECTED_MAKO_VERSION}" <<'PYEOF'
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

bundle_dir = Path(sys.argv[1]).resolve()
manifest_path = Path(sys.argv[2])
schema_path = Path(sys.argv[3])
expected_suite_version = sys.argv[4]
expected_mako_version = sys.argv[5]

MAKO_MAX_BYTES = 12 * 1024 * 1024  # 12 MiB
FORBIDDEN_MAKO_LIBS = ("libgtk", "libssl", "libcrypto", "libcurl", "libvterm", "libsqlite")
STANDARD_LIB_PATTERNS = (
    re.compile(r"^libc\.so(\.|$)"),
    re.compile(r"^libstdc\+\+\.so(\.|$)"),
    re.compile(r"^libm\.so(\.|$)"),
    re.compile(r"^libgcc_s\.so(\.|$)"),
    re.compile(r"^ld-linux.*\.so(\.|$)"),
    re.compile(r"^linux-vdso\.so(\.|$)"),
)


def is_standard_lib(soname: str) -> bool:
    base = os.path.basename(soname.strip())
    return any(p.match(base) for p in STANDARD_LIB_PATTERNS)


def is_elf_magic(path: Path) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def is_safe_relpath(relpath: str) -> bool:
    if not isinstance(relpath, str) or not relpath or relpath.startswith("/"):
        return False
    parts = relpath.split("/")
    if any(p in ("", ".", "..") for p in parts):
        return False
    return ".." not in relpath


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def live_ldd_external_deps(path: Path):
    if not is_elf_magic(path):
        raise RuntimeError(f"{path} is not a valid ELF binary (missing \\x7fELF magic)")
    proc = subprocess.run(["ldd", str(path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    combined = (proc.stdout + "\n" + proc.stderr).lower()
    if proc.returncode != 0:
        raise RuntimeError(f"ldd failed with exit code {proc.returncode} on {path}: {combined.strip()}")
    if "not a dynamic executable" in combined:
        raise RuntimeError(f"ldd reported 'not a dynamic executable' on {path}")
    if "not found" in proc.stdout.lower():
        raise RuntimeError(f"ldd reported missing shared libraries on {path}: {proc.stdout.strip()}")
    if "static-pie" in combined or "statically linked" in combined:
        return [], proc.stdout
    all_libs = []
    ext = []
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        tok = line.split()[0]
        if tok.startswith("("):
            continue
        soname = os.path.basename(tok)
        all_libs.append(soname)
        if not is_standard_lib(soname):
            ext.append(soname)
    if not all_libs:
        raise RuntimeError(f"ldd produced empty library list for dynamic ELF {path}")
    return list(dict.fromkeys(ext)), proc.stdout


manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
schema = json.loads(schema_path.read_text(encoding="utf-8"))
errors = []

try:
    import jsonschema  # type: ignore
    jsonschema.validate(instance=manifest, schema=schema)
    print("  [OK] jsonschema Draft 2020-12 validation passed")
except ImportError:
    print("  [OK] Built-in strict schema & contract validator active")
except Exception as exc:
    errors.append(f"jsonschema validation failed: {exc}")

required_top = [
    "suite_version",
    "mako_version",
    "schema_version",
    "created_utc",
    "platform",
    "arch",
    "contract",
    "budgets",
    "binaries",
    "symlinks",
    "scripts",
    "assets",
]
for k in required_top:
    if k not in manifest:
        errors.append(f"Missing top-level field: {k}")

if manifest.get("suite_version") != expected_suite_version:
    errors.append(
        f"suite_version mismatch (expected {expected_suite_version!r}, got {manifest.get('suite_version')!r})"
    )

if manifest.get("mako_version") != expected_mako_version:
    errors.append(
        f"mako_version mismatch (expected {expected_mako_version!r}, got {manifest.get('mako_version')!r})"
    )

if manifest.get("schema_version") != 1:
    errors.append(f"schema_version must be 1 (got {manifest.get('schema_version')!r})")

if not re.match(r"^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z$", str(manifest.get("created_utc", ""))):
    errors.append(f"Invalid created_utc format: {manifest.get('created_utc')!r}")

contract = manifest.get("contract", {})
if contract.get("telemetry_schema_version") != 1:
    errors.append(f"contract.telemetry_schema_version != 1 ({contract.get('telemetry_schema_version')!r})")
if contract.get("control_socket_protocol") != "af_unix_0600_json":
    errors.append(f"contract.control_socket_protocol != 'af_unix_0600_json' ({contract.get('control_socket_protocol')!r})")
if contract.get("ipc_protocol_version") != 1:
    errors.append(f"contract.ipc_protocol_version != 1 ({contract.get('ipc_protocol_version')!r})")

budgets = manifest.get("budgets", {})
if not isinstance(budgets, dict) or budgets.get("mako_max_bytes") != MAKO_MAX_BYTES:
    errors.append(f"budgets.mako_max_bytes must be {MAKO_MAX_BYTES} (got {budgets.get('mako_max_bytes') if isinstance(budgets, dict) else budgets!r})")

binaries = manifest.get("binaries", [])
if not isinstance(binaries, list) or len(binaries) < 2:
    errors.append("binaries must contain at least mako and mako-daemon")

allowed_names = {"mako", "mako-daemon", "mako-watchdog", "mako-dash", "warpgrid"}
seen_names = set()

for entry in binaries:
    name = entry.get("name")
    if name not in allowed_names:
        errors.append(f"Unexpected binary name: {name!r}")
        continue
    if name in seen_names:
        errors.append(f"Duplicate binary entry: {name}")
    seen_names.add(name)

    relpath = entry.get("relpath", f"bin/{name}")
    if not is_safe_relpath(relpath):
        errors.append(f"{name}: unsafe relpath: {relpath!r}")
        continue
    bin_path = bundle_dir / relpath
    if not bin_path.is_file():
        errors.append(f"Missing binary file: {relpath}")
        continue
    if not os.access(bin_path, os.X_OK):
        errors.append(f"Binary not executable: {relpath}")
    if not is_elf_magic(bin_path):
        errors.append(f"{name}: not a valid ELF binary ({relpath})")

    actual_size = bin_path.stat().st_size
    expected_size = entry.get("size_bytes")
    if actual_size != expected_size:
        errors.append(f"{name}: size_bytes mismatch (expected {expected_size}, got {actual_size})")

    actual_sha = sha256_file(bin_path)
    expected_sha = str(entry.get("sha256", "")).lower()
    if not re.match(r"^[0-9a-f]{64}$", expected_sha):
        errors.append(f"{name}: malformed sha256 in manifest: {expected_sha!r}")
    elif actual_sha != expected_sha:
        errors.append(f"{name}: sha256 mismatch (expected {expected_sha}, got {actual_sha})")

    ext_deps = entry.get("ldd_external_deps")
    if not isinstance(ext_deps, list):
        errors.append(f"{name}: ldd_external_deps must be a list")
    elif "ldd_external_dep_count" in entry and entry["ldd_external_dep_count"] != len(ext_deps):
        errors.append(f"{name}: ldd_external_dep_count != len(ldd_external_deps)")

    # Gate 2 & 7: strict size budget + live zero-external-dep ldd check on bin/mako
    if name == "mako":
        if actual_size > MAKO_MAX_BYTES:
            errors.append(f"mako size {actual_size} B exceeds 12 MiB budget ({MAKO_MAX_BYTES} B)")
        try:
            live_ext, raw_ldd = live_ldd_external_deps(bin_path)
            if live_ext:
                errors.append(f"mako has non-zero external .so dependencies: {live_ext}")
            raw_lower = raw_ldd.lower()
            for bad in FORBIDDEN_MAKO_LIBS:
                if bad in raw_lower:
                    errors.append(f"mako ldd references forbidden library '{bad}'")
            if ext_deps:
                errors.append(f"mako manifest ldd_external_deps must be empty (got {ext_deps})")
            print(f"  [OK] Gate 2: ldd bin/mako verified ZERO external .so deps (size={actual_size} B <= {MAKO_MAX_BYTES} B)")
        except Exception as exc:
            errors.append(f"mako live ldd audit failed: {exc}")

    if name == "mako-dash" and entry.get("optional") is not True:
        errors.append("mako-dash must be marked optional=true in manifest")

    print(
        f"  [OK] {name:<14} size={actual_size:>10} B  ext_ldd={len(ext_deps) if isinstance(ext_deps, list) else '?'}  sha256={actual_sha[:16]}..."
    )

for req in ("mako", "mako-daemon"):
    if req not in seen_names:
        errors.append(f"Required suite binary missing from manifest: {req}")

# Verify symlinks
expected_symlinks = {"cg-har": "mako", "warp-harness": "mako"}
seen_symlinks = {}
for sym in manifest.get("symlinks", []):
    sname = sym.get("name")
    relpath = sym.get("relpath", f"bin/{sname}")
    target = sym.get("target")
    if not is_safe_relpath(relpath):
        errors.append(f"Unsafe symlink relpath: {relpath!r}")
        continue
    sym_path = bundle_dir / relpath
    if not sym_path.is_symlink():
        errors.append(f"Expected symlink missing: {relpath}")
    else:
        actual_target = os.readlink(sym_path)
        if actual_target != target:
            errors.append(f"Symlink {relpath} target mismatch (expected {target!r}, got {actual_target!r})")
        if not sym_path.resolve().is_file():
            errors.append(f"Symlink {relpath} resolves to missing file")
    seen_symlinks[sname] = target

for req_sym, req_target in expected_symlinks.items():
    if seen_symlinks.get(req_sym) != req_target:
        errors.append(f"Required symlink bin/{req_sym} -> {req_target} missing from manifest")
    else:
        print(f"  [OK] symlink bin/{req_sym} -> {req_target}")

# Verify scripts (bin/mako-qwen)
seen_scripts = set()
for entry in manifest.get("scripts", []):
    name = entry.get("name")
    relpath = entry.get("relpath")
    seen_scripts.add(name)
    if not is_safe_relpath(relpath):
        errors.append(f"Unsafe script relpath: {relpath!r}")
        continue
    fpath = bundle_dir / relpath
    if not fpath.is_file():
        errors.append(f"Missing script file: {relpath}")
        continue
    if not os.access(fpath, os.X_OK):
        errors.append(f"Script not executable: {relpath}")
    actual_size = fpath.stat().st_size
    if actual_size != entry.get("size_bytes"):
        errors.append(f"Script {relpath}: size_bytes mismatch")
    actual_sha = sha256_file(fpath)
    if actual_sha != str(entry.get("sha256", "")).lower():
        errors.append(f"Script {relpath}: sha256 mismatch")
    print(f"  [OK] script {name:<11} size={actual_size:>10} B  sha256={actual_sha[:16]}...")

if "mako-qwen" not in seen_scripts:
    errors.append("Required script bin/mako-qwen missing from manifest")

# Verify assets (share/collie-trick/warpgrid-dash/*)
seen_assets = set()
for entry in manifest.get("assets", []):
    relpath = entry.get("relpath")
    seen_assets.add(relpath)
    if not is_safe_relpath(relpath):
        errors.append(f"Unsafe asset relpath: {relpath!r}")
        continue
    fpath = bundle_dir / relpath
    if not fpath.is_file():
        errors.append(f"Missing asset file: {relpath}")
        continue
    actual_size = fpath.stat().st_size
    if actual_size != entry.get("size_bytes"):
        errors.append(f"Asset {relpath}: size_bytes mismatch")
    actual_sha = sha256_file(fpath)
    if actual_sha != str(entry.get("sha256", "")).lower():
        errors.append(f"Asset {relpath}: sha256 mismatch")

for req_trick_file in ("trick.toml", "config.toml", "program.ts", "trick.ts", "AGENTS.md"):
    req_rel = f"share/collie-trick/warpgrid-dash/{req_trick_file}"
    if req_rel not in seen_assets:
        errors.append(f"Required Collie Trick asset missing from manifest: {req_rel}")

if not errors:
    print(f"  [OK] Verified {len(seen_assets)} Collie Trick asset(s) + contract v1 + version {expected_suite_version}")

if errors:
    for e in errors:
        print(f"  [FAIL] {e}", file=sys.stderr)
    sys.exit(1)
PYEOF

if [[ -f "${SUMS}" ]]; then
  echo "[verify] Gate 1b: Verifying SHA256SUMS (including verify_bundle.sh) via sha256sum -c..."
  if ! grep -Eq '^[0-9a-f]{64}  verify_bundle\.sh$' "${SUMS}"; then
    echo "[FAIL] SHA256SUMS missing integrity entry for verify_bundle.sh" >&2
    exit 1
  fi
  (cd "${BUNDLE_DIR}" && sha256sum -c SHA256SUMS)
else
  echo "[FAIL] Missing SHA256SUMS in ${BUNDLE_DIR}" >&2
  exit 1
fi

echo "[verify] Gate 3: Checking bin/mako --help (mako v4.4, --no-sandbox, dashboard) and symlinks..."
MAKO_HELP="$("${BUNDLE_DIR}/bin/mako" --help)"
for needle in "mako v4.4" "--no-sandbox" "dashboard"; do
  if ! grep -Fq -- "${needle}" <<<"${MAKO_HELP}"; then
    echo "[FAIL] bin/mako --help missing expected string: ${needle}" >&2
    exit 1
  fi
done
"${BUNDLE_DIR}/bin/cg-har" --help >/dev/null
"${BUNDLE_DIR}/bin/warp-harness" --help >/dev/null
echo "  [OK] bin/mako --help (+ cg-har, warp-harness) verified"

echo "[verify] Gate 4: Checking bin/mako-daemon --help and bin/mako-watchdog --help..."
"${BUNDLE_DIR}/bin/mako-daemon" --help >/dev/null
echo "  [OK] bin/mako-daemon --help exited 0"
if [[ -x "${BUNDLE_DIR}/bin/mako-watchdog" ]]; then
  "${BUNDLE_DIR}/bin/mako-watchdog" --help >/dev/null
  echo "  [OK] bin/mako-watchdog --help exited 0"
else
  echo "[FAIL] bin/mako-watchdog missing or not executable" >&2
  exit 1
fi

echo "[verify] Gate 5: Checking optional bin/mako-dash --version..."
if [[ -x "${BUNDLE_DIR}/bin/mako-dash" ]]; then
  DASH_VER="$(env -u DISPLAY -u WAYLAND_DISPLAY "${BUNDLE_DIR}/bin/mako-dash" --version)"
  echo "  [OK] bin/mako-dash --version exited 0: ${DASH_VER}"
else
  echo "  [INFO] Optional bin/mako-dash not present (headless-only bundle)"
fi

echo "[verify] Gate 6: Checking bin/mako-qwen syntax and Collie Trick warpgrid-dash..."
bash -n "${BUNDLE_DIR}/bin/mako-qwen"
echo "  [OK] bin/mako-qwen passed bash -n"

TRICK_DIR="${BUNDLE_DIR}/share/collie-trick/warpgrid-dash"
if [[ ! -f "${TRICK_DIR}/trick.toml" ]]; then
  echo "[FAIL] Missing ${TRICK_DIR}/trick.toml" >&2
  exit 1
fi
echo "  [OK] ${TRICK_DIR}/trick.toml present"

COLLIE_BIN=""
if command -v collie >/dev/null 2>&1; then
  COLLIE_BIN="$(command -v collie)"
elif [[ -x "${HOME}/.local/bin/collie" ]]; then
  COLLIE_BIN="${HOME}/.local/bin/collie"
fi
if [[ -n "${COLLIE_BIN}" ]]; then
  "${COLLIE_BIN}" trick check "${TRICK_DIR}" >/dev/null
  echo "  [OK] collie trick check passed via ${COLLIE_BIN}"
else
  echo "  [INFO] collie CLI not installed; skipped live 'collie trick check'"
fi

echo "[PASS] WarpGrid + MAKO Suite bundle verified successfully: ${BUNDLE_DIR}"
VERIFY_BODY_EOF

chmod 0755 "${BUNDLE_DIR}/verify_bundle.sh"

echo "[bundle] Generating manifest.json & SHA256SUMS (strict ELF/ldd audit + release gates)..."
python3 - "${BUNDLE_DIR}" "${SUITE_VERSION}" "${MAKO_VERSION}" "${PLATFORM}" "${ARCH}" "${BUNDLE_NAME}" "${GIT_COMMIT}" <<'PYEOF'
import datetime
import json
import os
import re
import subprocess
import sys
from pathlib import Path

bundle_dir = Path(sys.argv[1]).resolve()
suite_version = sys.argv[2]
mako_version = sys.argv[3]
platform_name = sys.argv[4]
arch_name = sys.argv[5]
bundle_name = sys.argv[6]
git_commit = sys.argv[7]

MAKO_MAX_BYTES = 12 * 1024 * 1024  # 12 MiB
FORBIDDEN_MAKO_LIBS = ("libgtk", "libssl", "libcrypto", "libcurl", "libvterm", "libsqlite")

STANDARD_LIB_PATTERNS = (
    re.compile(r"^libc\.so(\.|$)"),
    re.compile(r"^libstdc\+\+\.so(\.|$)"),
    re.compile(r"^libm\.so(\.|$)"),
    re.compile(r"^libgcc_s\.so(\.|$)"),
    re.compile(r"^ld-linux.*\.so(\.|$)"),
    re.compile(r"^linux-vdso\.so(\.|$)"),
)


def is_standard_lib(soname: str) -> bool:
    base = os.path.basename(soname.strip())
    return any(p.match(base) for p in STANDARD_LIB_PATTERNS)


def is_elf_magic(path: Path) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def sha256_file(path: Path) -> str:
    out = subprocess.check_output(["sha256sum", str(path)], text=True)
    return out.split()[0].lower()


def audit_ldd(path: Path):
    if not is_elf_magic(path):
        raise RuntimeError(f"Refusing non-ELF binary {path} (missing \\x7fELF magic)")
    proc = subprocess.run(["ldd", str(path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    combined = (proc.stdout + "\n" + proc.stderr).lower()
    if proc.returncode != 0:
        raise RuntimeError(f"ldd failed with exit code {proc.returncode} on {path}: {combined.strip()}")
    if "not a dynamic executable" in combined:
        raise RuntimeError(f"ldd reported 'not a dynamic executable' on {path}")
    if "not found" in proc.stdout.lower():
        raise RuntimeError(f"ldd reported unresolved shared libraries on {path}: {proc.stdout.strip()}")
    if "static-pie" in combined:
        return "static-pie", [], proc.stdout
    if "statically linked" in combined:
        return "static", [], proc.stdout

    all_libs = []
    ext = []
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        tok = line.split()[0]
        if tok.startswith("("):
            continue
        soname = os.path.basename(tok)
        all_libs.append(soname)
        if not is_standard_lib(soname):
            ext.append(soname)
    if not all_libs:
        raise RuntimeError(f"ldd returned empty library output for dynamic ELF {path}")
    ext = list(dict.fromkeys(ext))
    return "dynamic", ext, proc.stdout


def probe_version(name: str, path: Path) -> str:
    if name == "mako":
        return f"mako-{mako_version}+{git_commit}"
    if name == "mako-daemon":
        return f"mako-daemon-{mako_version}+{git_commit}"
    if name == "mako-watchdog":
        return f"mako-watchdog-{mako_version}+{git_commit}"
    for flag in ("--version", "-V", "--help"):
        try:
            env = os.environ.copy()
            env.pop("DISPLAY", None)
            env.pop("WAYLAND_DISPLAY", None)
            proc = subprocess.run(
                [str(path), flag],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=8,
                env=env,
            )
            if proc.returncode == 0:
                text = (proc.stdout or proc.stderr).strip()
                if text:
                    return text.splitlines()[0].strip()[:120]
        except Exception:
            pass
    return f"{name}-{suite_version}"


ordered_specs = [
    ("mako", False),
    ("mako-daemon", False),
    ("mako-watchdog", False),
    ("mako-dash", True),
    ("warpgrid", True),
]

binaries = []
gate_errors = []
for name, is_opt in ordered_specs:
    relpath = f"bin/{name}"
    full_path = bundle_dir / relpath
    if not full_path.exists():
        continue
    digest = sha256_file(full_path)
    size_bytes = int(subprocess.check_output(["stat", "-c%s", str(full_path)], text=True).strip())
    try:
        linking, ext_deps, raw_ldd = audit_ldd(full_path)
    except Exception as exc:
        print(f"ERROR: {name} ELF/ldd audit failed: {exc}", file=sys.stderr)
        sys.exit(1)

    if name == "mako":
        if size_bytes > MAKO_MAX_BYTES:
            gate_errors.append(
                f"mako binary size {size_bytes} bytes exceeds 12 MiB release budget ({MAKO_MAX_BYTES} bytes)"
            )
        if len(ext_deps) != 0:
            gate_errors.append(
                f"mako binary has {len(ext_deps)} external ldd dependencies (must be 0): {ext_deps}"
            )
        raw_lower = raw_ldd.lower()
        for bad in FORBIDDEN_MAKO_LIBS:
            if bad in raw_lower:
                gate_errors.append(f"mako ldd output references forbidden library '{bad}'")

    version = probe_version(name, full_path)

    binaries.append(
        {
            "name": name,
            "relpath": relpath,
            "version": version,
            "sha256": digest,
            "size_bytes": size_bytes,
            "linking": linking,
            "optional": is_opt,
            "ldd_external_deps": ext_deps,
            "ldd_external_dep_count": len(ext_deps),
        }
    )

if gate_errors:
    for err in gate_errors:
        print(f"ERROR: release gate violation: {err}", file=sys.stderr)
    sys.exit(1)

symlinks = []
for sym_name in ("cg-har", "warp-harness"):
    relpath = f"bin/{sym_name}"
    full_path = bundle_dir / relpath
    if full_path.is_symlink():
        symlinks.append(
            {
                "name": sym_name,
                "relpath": relpath,
                "target": os.readlink(full_path),
            }
        )

scripts = []
qwen_path = bundle_dir / "bin/mako-qwen"
if qwen_path.is_file():
    scripts.append(
        {
            "name": "mako-qwen",
            "relpath": "bin/mako-qwen",
            "sha256": sha256_file(qwen_path),
            "size_bytes": qwen_path.stat().st_size,
            "optional": False,
        }
    )

assets = []
trick_root = bundle_dir / "share/collie-trick/warpgrid-dash"
if trick_root.is_dir():
    for fname in ("trick.toml", "config.toml", "program.ts", "trick.ts", "AGENTS.md"):
        fpath = trick_root / fname
        if fpath.is_file():
            rel = f"share/collie-trick/warpgrid-dash/{fname}"
            assets.append(
                {
                    "component": "collie-trick/warpgrid-dash",
                    "relpath": rel,
                    "sha256": sha256_file(fpath),
                    "size_bytes": fpath.stat().st_size,
                }
            )

manifest = {
    "suite_version": suite_version,
    "mako_version": mako_version,
    "schema_version": 1,
    "created_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "platform": platform_name,
    "arch": arch_name,
    "bundle_name": bundle_name,
    "build_profile": "release",
    "git_commit": git_commit,
    "contract": {
        "telemetry_schema_version": 1,
        "control_socket_protocol": "af_unix_0600_json",
        "ipc_protocol_version": 1,
    },
    "budgets": {
        "mako_max_bytes": MAKO_MAX_BYTES,
    },
    "binaries": binaries,
    "symlinks": symlinks,
    "scripts": scripts,
    "assets": assets,
}

manifest_path = bundle_dir / "manifest.json"
with open(manifest_path, "w", encoding="utf-8") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")

# Backwards-compatible alias suite-manifest.json -> manifest.json
compat_manifest = bundle_dir / "suite-manifest.json"
if compat_manifest.exists() or compat_manifest.is_symlink():
    compat_manifest.unlink()
os.symlink("manifest.json", compat_manifest)

# Write standard SHA256SUMS covering every packaged file + install.sh + verify_bundle.sh + manifests + schema
sums_lines = []
for entry in binaries:
    sums_lines.append(f"{entry['sha256']}  {entry['relpath']}")
for entry in scripts:
    sums_lines.append(f"{entry['sha256']}  {entry['relpath']}")
for entry in assets:
    sums_lines.append(f"{entry['sha256']}  {entry['relpath']}")
for meta_rel in (
    "install.sh",
    "verify_bundle.sh",
    "manifest.json",
    "suite-manifest.json",
    "suite-manifest.schema.json",
):
    meta_sha = sha256_file(bundle_dir / meta_rel)
    sums_lines.append(f"{meta_sha}  {meta_rel}")

with open(bundle_dir / "SHA256SUMS", "w", encoding="utf-8") as f:
    f.write("\n".join(sums_lines) + "\n")
PYEOF

echo "[bundle] Running pre-tarball self-verification gate (verify_bundle.sh --schema ${SCHEMA_SRC})..."
if ! "${BUNDLE_DIR}/verify_bundle.sh" --schema "${SCHEMA_SRC}"; then
  echo "ERROR: pre-tarball verify_bundle.sh gate failed; aborting without creating tarball." >&2
  exit 1
fi

TARBALL_PATH=""
if [[ "${CREATE_TARBALL}" -eq 1 ]]; then
  TARBALL_PATH="${OUT_REAL}/${BUNDLE_NAME}.tar.gz"
  tar -C "${OUT_REAL}" -czf "${TARBALL_PATH}" "${BUNDLE_NAME}"
  (cd "${OUT_REAL}" && sha256sum "${BUNDLE_NAME}.tar.gz" > "${BUNDLE_NAME}.tar.gz.sha256")
  echo "[bundle] Created tarball: ${TARBALL_PATH} ($(stat -c%s "${TARBALL_PATH}") bytes)"
fi

echo "[bundle] Bundle directory: ${BUNDLE_DIR}"
echo "[bundle] Verify with:      ${BUNDLE_DIR}/verify_bundle.sh"
echo "[bundle] Install with:     ${BUNDLE_DIR}/install.sh --prefix <dir>"
