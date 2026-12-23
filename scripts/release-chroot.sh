#!/bin/bash
# Builds the Linux release inside a Debian bullseye chroot, so the binary
# only needs glibc 2.31 or newer. Needs sudo and debootstrap. The chroot
# is kept in $ROOT for the next run.
#
# usage: scripts/release-chroot.sh [DATA_DIR]
set -euo pipefail

src=$(cd "$(dirname "$0")/.." && pwd)
ROOT=${ROOT:-/opt/sgbuild}
CMAKE_VERSION=3.31.6
SDL_VERSION=2.32.8
data=${1:-$src/SmokinGuns.orig}
data=$(cd "$data" && pwd)

packages=ca-certificates,curl,git,ninja-build,pkg-config,python3,binutils,gcc,libc6-dev,\
libx11-dev,libxext-dev,libxrandr-dev,libxcursor-dev,libxi-dev,libxinerama-dev,libxss-dev,\
libxxf86vm-dev,libxfixes-dev,libwayland-dev,libxkbcommon-dev,wayland-protocols,\
libegl1-mesa-dev,libgl1-mesa-dev,libgles2-mesa-dev,libpulse-dev,libasound2-dev,\
libdbus-1-dev,libudev-dev,libdrm-dev,libgbm-dev

if [ ! -x "$ROOT/bin/bash" ]; then
	sudo debootstrap --variant=buildd --include="$packages" bullseye "$ROOT" http://deb.debian.org/debian
fi

mounts=()
cleanup() {
	for ((i = ${#mounts[@]} - 1; i >= 0; i--)); do
		sudo umount -l "${mounts[$i]}" || true
	done
}
trap cleanup EXIT

bind() {
	sudo mkdir -p "$2"
	if ! mountpoint -q "$2"; then
		sudo mount --bind "$1" "$2"
		mounts+=("$2")
	fi
}
if ! mountpoint -q "$ROOT/proc"; then
	sudo mount -t proc proc "$ROOT/proc"
	mounts+=("$ROOT/proc")
fi
# in a container /dev/null and friends can be mounts of their own, so take
# those along; as a slave, so that unmounting it leaves the real /dev alone
if ! mountpoint -q "$ROOT/dev"; then
	sudo mount --rbind /dev "$ROOT/dev"
	mounts+=("$ROOT/dev")
	sudo mount --make-rslave "$ROOT/dev"
fi
bind "$src" "$ROOT/src"
bind "$data" "$ROOT/data"
sudo cp /etc/resolv.conf "$ROOT/etc/resolv.conf"

sudo chroot "$ROOT" /bin/bash -euo pipefail -c "
cd /opt
if [ ! -x cmake/bin/cmake ]; then
	curl -sSL https://github.com/Kitware/CMake/releases/download/v$CMAKE_VERSION/cmake-$CMAKE_VERSION-linux-x86_64.tar.gz | tar xz
	mv cmake-$CMAKE_VERSION-linux-x86_64 cmake
fi
if [ ! -f sdl2/lib/libSDL2.a ]; then
	curl -sSL https://github.com/libsdl-org/SDL/releases/download/release-$SDL_VERSION/SDL2-$SDL_VERSION.tar.gz | tar xz
	/opt/cmake/bin/cmake -S SDL2-$SDL_VERSION -B SDL2-$SDL_VERSION/build -G Ninja \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/sdl2 \
		-DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_STATIC_PIC=ON -DSDL_TEST=OFF \
		-DSDL_JACK=OFF -DSDL_SNDIO=OFF -DSDL_IBUS=OFF -DSDL_RPATH=OFF -DSDL_KMSDRM=OFF \
		-DSDL_X11_SHARED=ON -DSDL_WAYLAND_SHARED=ON -DSDL_PULSEAUDIO_SHARED=ON -DSDL_ALSA_SHARED=ON
	ninja -C SDL2-$SDL_VERSION/build install
fi
"

# build as the calling user so the outputs in the workspace are theirs
sudo chroot --userspec="$(id -u):$(id -g)" "$ROOT" /usr/bin/env -i HOME=/tmp PATH=/usr/bin:/bin \
	CMAKE=/opt/cmake/bin/cmake SDL2_DIR=/opt/sdl2/lib/cmake/SDL2 BUILD_DIR=/src/build-release \
	/bin/bash /src/scripts/build-release.sh /data
