#!/bin/bash
# Builds the single-file release: the client with the renderer linked in
# and the game data and native modules appended as a pak.
#
# usage: scripts/build-release.sh [DATA_DIR]
#
# DATA_DIR is an installed copy of Smokin' Guns 1.1 to take the game data
# from (default: SmokinGuns.orig). Set CMAKE to pick a cmake binary and
# SDL2_DIR to point at a static SDL2's cmake directory. On Linux, run this
# somewhere with an old glibc (scripts/release-chroot.sh sets one up) so
# the result runs on older distributions too. TARGET=windows cross-builds
# with MinGW-w64 (see scripts/build-windows.sh). For debugging, set
# BUILD_TYPE=RelWithDebInfo and NOSTRIP=1.
set -euo pipefail

src=$(cd "$(dirname "$0")/.." && pwd)
data=${1:-$src/SmokinGuns.orig}
cmake=${CMAKE:-cmake}
build=${BUILD_DIR:-$src/build-release}
dist=$src/dist

# macOS still ships bash 3.2, where set -u rejects expanding an empty array;
# hence the ${extra[@]+...} below
extra=()
strip=strip
arch=$(uname -m)
case "${TARGET:-$(uname -s)}" in
	Linux) os=linux; exe=smokinguns; dll=.so
		extra=(-DUSE_INTERNAL_SDL=OFF
			-DCMAKE_EXE_LINKER_FLAGS=-static-libgcc -DCMAKE_SHARED_LINKER_FLAGS=-static-libgcc) ;;
	# the app bundle carries the SDL dylib that comes with the source
	Darwin) os=macos; exe=smokinguns; dll=.dylib ;;
	windows) os=windows; exe=smokinguns.exe; dll=.dll; arch=x86_64
		strip=x86_64-w64-mingw32-strip
		# link the MinGW runtime in so the exe needs only system DLLs
		extra=(-DUSE_INTERNAL_SDL=OFF
			-DCMAKE_TOOLCHAIN_FILE="$src/cmake/toolchains/mingw-w64-x86_64.cmake"
			-DCMAKE_EXE_LINKER_FLAGS=-static -DCMAKE_SHARED_LINKER_FLAGS=-static) ;;
	*) echo "unsupported target" >&2; exit 1 ;;
esac
# module names inside the pak, by the ARCH_STRING the game was built for;
# macOS builds are universal
archs=$arch
[ $os = macos ] && archs="arm64 x86_64" && arch=universal

for f in "$data/smokinguns/sg_pak0.pk3" "$data/smokinguns/included_fanpak0.pk3" "$data/baseq3/pak0.pk3"; do
	[ -f "$f" ] || { echo "missing $f" >&2; exit 1; }
done

"$cmake" -S "$src" -B "$build" -G Ninja \
	-DCMAKE_BUILD_TYPE=${BUILD_TYPE:-Release} \
	-DBUILD_SERVER=OFF \
	-DBUILD_RENDERER_GL2=OFF \
	-DBUILD_GAME_QVMS=OFF \
	-DUSE_RENDERER_DLOPEN=OFF \
	-DUSE_HTTP=OFF \
	-DUSE_OPENAL=OFF \
	${extra[@]+"${extra[@]}"} \
	${SDL2_DIR:+-DSDL2_DIR="$SDL2_DIR"}
"$cmake" --build "$build"

out=$build/${BUILD_TYPE:-Release}
[ -d "$out" ] || out=$build
mods=$out/modules/smokinguns

stage=$build/stage
rm -rf "$stage"
mkdir -p "$stage" "$dist"
if [ $os = macos ]; then
	cp "$out/$exe.app/Contents/MacOS/$exe" "$stage/$exe"
else
	cp "$out/$exe" "$stage/$exe"
fi
for m in cgame qagame ui; do
	cp "$mods/$m$dll" "$stage/$m$dll"
done
[ -n "${NOSTRIP:-}" ] || $strip "$stage"/* 2>/dev/null || $strip -x "$stage"/*

args=()
for m in cgame qagame ui; do
	for a in $archs; do
		args+=("bin/$m$a$dll=$stage/$m$dll")
	done
done
args+=("$src/assets")
for f in "$data"/smokinguns/*.cfg; do
	b=$(basename "$f")
	[ "$b" = default.cfg ] || args+=("$b=$f")
done
args+=("$data/smokinguns/sg_pak0.pk3" "$data/smokinguns/included_fanpak0.pk3" "$data/baseq3/pak0.pk3")

python3 "$src/scripts/make-pak.py" "$stage/data.pk3" "${args[@]}"

if [ $os = macos ]; then
	# appending to a Mach-O breaks its signature, so the pak goes in the
	# bundle's Resources, where Sys_EmbeddedPakPath looks for it
	app="$dist/Smokin' Guns.app"
	rm -rf "$app"
	cp -R "$out/$exe.app" "$app"
	cp "$stage/$exe" "$app/Contents/MacOS/$exe"
	cp "$stage/data.pk3" "$app/Contents/Resources/smokinguns.pk3"
	codesign --force --deep --sign - --entitlements "$src/cmake/entitlements.plist" "$app"
	(cd "$dist" && rm -f smokinguns-macos.zip && ditto -c -k --keepParent "Smokin' Guns.app" smokinguns-macos.zip)
	ls -l "$dist/smokinguns-macos.zip"
else
	target=$dist/smokinguns-$os-$arch
	[ $os = windows ] && target=$target.exe
	cat "$stage/$exe" "$stage/data.pk3" > "$target"
	chmod 755 "$target"
	ls -l "$target"
fi
