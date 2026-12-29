#!/bin/sh
# RVT-H Tool (librvth/tests)
# gen_wia_matrix.sh: Generate WIA/RVZ test matrix variants via dolphin-tool.
#
# Copyright (c) 2018-2025 by David Korth.
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Generates WIA/RVZ variants from one source image so the non-zstd codecs and
# the WIA container get test coverage. The natural corpus is RVZ+zstd only.
#
# Usage: gen_wia_matrix.sh <source-image> <output-dir> [user-dir]
set -e

SRC="$1"
OUT="$2"
USERDIR="${3:-$OUT/.dtuser}"
if [ -z "$SRC" ] || [ -z "$OUT" ]; then
	echo "usage: $0 <source-image> <output-dir> [user-dir]" >&2
	exit 1
fi
mkdir -p "$OUT" "$USERDIR"

# RVZ: test every supported codec with 32 KiB, 128 KiB and 2 MiB blocks.
# -l (compression level) is mandatory for every codec except 'none'; the
# actual level doesn't affect correctness, just ratio/speed, so use a fixed
# middling value throughout.
for c in none zstd bzip2 lzma lzma2; do
	for b in 32768 131072 2097152; do
		echo "rvz  $c  $b"
		if [ "$c" = "none" ]; then
			dolphin-tool convert -u "$USERDIR" -f rvz -c "$c" -b "$b" \
				-i "$SRC" -o "$OUT/matrix-rvz-$c-$b.rvz"
		else
			dolphin-tool convert -u "$USERDIR" -f rvz -c "$c" -l 5 -b "$b" \
				-i "$SRC" -o "$OUT/matrix-rvz-$c-$b.rvz"
		fi
	done
done

# Use the minimum WIA block size. Zstd is RVZ-only, and dolphin-tool
# does not offer PURGE as an output codec.
for c in none bzip2 lzma lzma2; do
	echo "wia  $c  2097152"
	if [ "$c" = "none" ]; then
		dolphin-tool convert -u "$USERDIR" -f wia -c "$c" -b 2097152 \
			-i "$SRC" -o "$OUT/matrix-wia-$c.wia"
	else
		dolphin-tool convert -u "$USERDIR" -f wia -c "$c" -l 5 -b 2097152 \
			-i "$SRC" -o "$OUT/matrix-wia-$c.wia"
	fi
done

# A 4 MiB RVZ chunk spans two 2 MiB groups. Use a partitioned image
# to exercise multiple exception lists per chunk.
echo "rvz  zstd  4194304 (m_excListsPerChunk > 1)"
dolphin-tool convert -u "$USERDIR" -f rvz -c zstd -l 5 -b 4194304 \
	-i "$SRC" -o "$OUT/matrix-rvz-zstd-4194304.rvz"

echo "generated $(ls -1 "$OUT" | grep -c '\.\(rvz\|wia\)$') variants in $OUT"
