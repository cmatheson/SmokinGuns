#!/bin/bash
# Gets the official Smokin' Guns 1.1 release, for its game data. Our own
# mirror (the gamedata-1.1 release on GitHub, tagged v1.1) is tried first, then the
# official site. The zip is kept in build-data for the next run.
#
# usage: scripts/fetch-data.sh [DATA_DIR]
#
# DATA_DIR is where to unpack it (default: SmokinGuns.orig). Nothing
# happens if it already has the game data.
set -euo pipefail

src=$(cd "$(dirname "$0")/.." && pwd)
data=${1:-$src/SmokinGuns.orig}
zip=$src/build-data/Smokin_Guns_1.1.zip
# as published on https://www.smokin-guns.org/downloads
md5=f6eac64fa534fa9ff121dda5fd2dba44
urls=(
	https://github.com/jewel/SmokinGuns/releases/download/v1.1/Smokin_Guns_1.1.zip
	https://www.smokin-guns.org/downloads/Smokin_Guns_1.1.zip
)

if [ -f "$data/smokinguns/sg_pak0.pk3" ]; then
	echo "$data already has the game data"
	exit 0
fi
[ ! -e "$data" ] || { echo "$data exists but has no game data; move it away first" >&2; exit 1; }

check() {
	[ -f "$1" ] && [ "$(openssl md5 -r "$1" | cut -d' ' -f1)" = $md5 ]
}

mkdir -p "$(dirname "$zip")"
if ! check "$zip"; then
	for url in "${urls[@]}"; do
		echo "downloading $url"
		if curl -fSL --no-progress-meter --retry 3 -o "$zip.part" "$url" && check "$zip.part"; then
			mv "$zip.part" "$zip"
			break
		fi
		echo "no good copy at $url" >&2
		rm -f "$zip.part"
	done
	[ -f "$zip" ] && check "$zip" || { echo "could not get Smokin_Guns_1.1.zip" >&2; exit 1; }
fi

# unpack beside the destination so a failure doesn't leave half of it there
tmp=$(mktemp -d "$data.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
unzip -q "$zip" -d "$tmp"
mv "$tmp/Smokin' Guns 1.1" "$data"
echo "unpacked to $data"
