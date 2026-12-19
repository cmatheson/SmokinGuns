#!/bin/bash
# Rebuild a Bank Robbery map's AAS without its botclip.
#
# usage: scripts/build-aas.sh MAP...   (e.g. br_ghosttown)
#
# Mappers botclipped whole maps down to the streets the bots of old could
# get around, leaving the vaults and escapes out of the routing. This
# compiles a fresh AAS with bspc, patched to leave botclip out
# (misc/bspc/nobotclip.patch), gives it the checksum the game expects and
# puts it in assets/maps with a .nobotclip marker, which also tells the
# game to let bots walk through botclip on that map.
set -e
src=$(cd "$(dirname "$0")/.." && pwd)
data=$src/SmokinGuns.orig/smokinguns
work=${BSPC_WORK:-/tmp/bspc-build}
mkdir -p "$work"
if [ ! -x "$work/bspc/bspc" ]; then
	git clone -q https://github.com/bnoordhuis/bspc.git "$work/bspc"
	git -C "$work/bspc" checkout -q 6c11357
	git -C "$work/bspc" apply "$src/misc/bspc/nobotclip.patch"
	make -C "$work/bspc" -j"$(nproc)" CC="gcc -std=gnu99 -Wno-error=implicit-function-declaration -Wno-error=incompatible-pointer-types -Wno-error=int-conversion -fcommon" >/dev/null 2>&1
fi
for m in "$@"; do
	pak=
	for p in "$data"/*.pk3; do
		unzip -l "$p" "maps/$m.bsp" >/dev/null 2>&1 && pak=$p
	done
	[ -n "$pak" ] || { echo "$m: not found" >&2; exit 1; }
	rm -rf "$work/$m" && mkdir -p "$work/$m"
	unzip -p "$pak" "maps/$m.bsp" > "$work/$m/$m.bsp"
	unzip -p "$pak" "maps/$m.aas" > "$work/$m/orig.aas"
	(cd "$work/$m" && "$work/bspc/bspc" -forcesidesvisible -nobotclip -bsp2aas "$m.bsp" -output "$work/$m/" >run.txt 2>&1)
	mkdir -p "$src/assets/maps"
	cp "$work/$m/$m.aas" "$src/assets/maps/$m.aas"
	python3 "$src/scripts/aas-checksum.py" "$src/assets/maps/$m.aas" "$work/$m/orig.aas"
	echo "AAS built with bspc -nobotclip" > "$src/assets/maps/$m.nobotclip"
	echo "$m: $(grep -a 'areas stored' "$work/$m/bspc.log" | tr -s ' ')"
done
