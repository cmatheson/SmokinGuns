#!/bin/bash
# Cross-builds the single-file Windows release with MinGW-w64, including a
# static SDL2 built from source (kept in build-windows-deps).
#
# usage: scripts/build-windows.sh [DATA_DIR]
set -euo pipefail

src=$(cd "$(dirname "$0")/.." && pwd)
deps=$src/build-windows-deps
SDL_VERSION=2.32.8
toolchain=$src/cmake/toolchains/mingw-w64-x86_64.cmake

if [ ! -f "$deps/sdl2/lib/libSDL2.a" ]; then
	mkdir -p "$deps"
	(cd "$deps" && curl -sSL https://github.com/libsdl-org/SDL/releases/download/release-$SDL_VERSION/SDL2-$SDL_VERSION.tar.gz | tar xz)
	cmake -S "$deps/SDL2-$SDL_VERSION" -B "$deps/SDL2-$SDL_VERSION/build" -G Ninja \
		-DCMAKE_TOOLCHAIN_FILE="$toolchain" -DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$deps/sdl2" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF
	ninja -C "$deps/SDL2-$SDL_VERSION/build" install
fi

TARGET=windows SDL2_DIR="$deps/sdl2/lib/cmake/SDL2" BUILD_DIR="$src/build-windows" \
	exec "$src/scripts/build-release.sh" "$@"
