#!/usr/bin/env bash
# Cross-compile static Windows x64 mako.exe (zero external DLL dependencies)
# using the local Docker image `mako-win64-builder:latest` (MinGW-w64 POSIX threads).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${MAKO_WIN64_IMAGE:-mako-win64-builder:latest}"
JOBS="${JOBS:-$(nproc)}"
OUT_DIR="${ROOT_DIR}/dist/mako-win64"
OBJ_DIR="${ROOT_DIR}/build/win64/obj"

mkdir -p "${OUT_DIR}" "${OBJ_DIR}"

docker run --rm \
  -u "$(id -u):$(id -g)" \
  -v "${ROOT_DIR}:/src" \
  -w /src \
  -e "JOBS=${JOBS}" \
  "${IMAGE}" \
  bash -euo pipefail -c '
    CXX=x86_64-w64-mingw32-g++
    CC=x86_64-w64-mingw32-gcc
    CXXFLAGS="-O3 -std=c++20 -Iinclude -Ithird_party/sqlite -D_WIN32_WINNT=0x0A00 -DNOMINMAX -DWIN32_LEAN_AND_MEAN -pthread -Wall -Wextra -Wno-unused-parameter -Wno-unused-function"
    SQLITE_CFLAGS="-O2 -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_DQS=0 -w"

    CPP_SRCS=(
      src/core/*.cpp
      src/tui/*.cpp
      src/runtime/*.cpp
      src/storage/*.cpp
      src/warpgrid/*.cpp
      src/supervisor/*.cpp
      src/ecosystem/*.cpp
      src/cli/*.cpp
    )

    FILTERED_CPP=()
    for f in "${CPP_SRCS[@]}"; do
      case "$f" in
        src/tui/libvterm_backend.cpp|src/runtime/pty_shell.cpp) continue ;;
      esac
      FILTERED_CPP+=("$f")
    done

    echo "[win64] Compiling ${#FILTERED_CPP[@]} C++20 units + sqlite3.c with -j${JOBS}..."

    # Compile sqlite3.c if needed
    mkdir -p build/win64/obj/third_party/sqlite
    SQLITE_OBJ="build/win64/obj/third_party/sqlite/sqlite3.o"
    if [ ! -f "${SQLITE_OBJ}" ] || [ third_party/sqlite/sqlite3.c -nt "${SQLITE_OBJ}" ]; then
      ${CC} ${SQLITE_CFLAGS} -c third_party/sqlite/sqlite3.c -o "${SQLITE_OBJ}"
    fi

    # Compile C++ units in parallel
    export CXX CXXFLAGS
    printf "%s\n" "${FILTERED_CPP[@]}" | xargs -P "${JOBS}" -I{} bash -c '\''
      src="$1"
      obj="build/win64/obj/${src%.cpp}.o"
      mkdir -p "$(dirname "$obj")"
      if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ]; then
        ${CXX} ${CXXFLAGS} -c "$src" -o "$obj"
      fi
    '\'' _ {}

    OBJS=("${SQLITE_OBJ}")
    for f in "${FILTERED_CPP[@]}"; do
      OBJS+=("build/win64/obj/${f%.cpp}.o")
    done

    echo "[win64] Linking static dist/mako-win64/mako.exe..."
    ${CXX} -O3 -pthread -static -static-libgcc -static-libstdc++ -s \
      -o dist/mako-win64/mako.exe \
      "${OBJS[@]}" \
      -lws2_32 -lbcrypt -lcrypt32

    echo "[win64] Verifying PE64 binary & DLL imports:"
    file dist/mako-win64/mako.exe
    ls -lh dist/mako-win64/mako.exe
    x86_64-w64-mingw32-objdump -p dist/mako-win64/mako.exe | grep "DLL Name:"
  '
