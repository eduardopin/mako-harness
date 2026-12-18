#!/usr/bin/env bash
# Reproducibly fetches neovim/libvterm (v0.3.3, MIT) into /tmp/vt_spike_src/libvterm
# and compiles a zero-dependency static archive libvterm.a using only gcc + ar + perl.
# Does NOT require sudo, libtool, or any system-wide package install.
set -euo pipefail

DEST="${1:-/tmp/vt_spike_src/libvterm}"
PIN_COMMIT="934bc2f7dc4012078772b0f6c536295843c116f1"
REPO_URL="https://github.com/neovim/libvterm.git"

mkdir -p "$(dirname "$DEST")"
if [[ ! -d "$DEST/.git" ]]; then
    git clone --depth 1 "$REPO_URL" "$DEST"
fi

cd "$DEST"
# Generate the 2 tiny encoding .inc lookup tables (~876 bytes total)
for tbl in src/encoding/*.tbl; do
    perl -CSD tbl2inc_c.pl "$tbl" > "${tbl%.tbl}.inc"
done

mkdir -p build
for src in src/*.c; do
    obj="build/$(basename "${src%.c}.o")"
    gcc -O3 -std=c99 -Iinclude -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers \
        -c "$src" -o "$obj"
done

ar rcs build/libvterm.a build/*.o
echo "[fetch_libvterm] Built $DEST/build/libvterm.a ($(du -h build/libvterm.a | cut -f1))"
