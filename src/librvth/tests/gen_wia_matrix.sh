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

# RVZ: every codec it defines, at three block sizes -- 32 KB (RVZ's minimum),
# 128 KB (the corpus default), and 2 MB (WIA's minimum, and the size needed
# to drive m_excListsPerChunk > 1 on a partitioned source: see the report).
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

# WIA: requires a 2 MB-aligned block size at minimum, so there is only one
# block size to test. Two codecs dolphin-tool's CLI will not produce here:
#
# - zstd: rejected outright ("Compression type is not supported for the
#   container format") -- confirmed empirically. ZSTD postdates WIA; only
#   RVZ ever uses it (WIABlob.cpp's Initialize() rejects it the same way).
# - purge: not one of the CLI's `-c` choices at all (`none`, `zstd`, `bzip2`,
#   `lzma`, `lzma2` are the only ones dolphin-tool's option parser accepts).
#   PurgeCompressor exists in Dolphin's source and the format documents it,
#   but current dolphin-tool never selects it, so no real file is available
#   to validate a decoder against. Per owner decision, PURGE is therefore
#   refused outright rather than implemented -- WiaDecompressor::isAvailable()
#   returns false for it and WiaReader rejects it at open. See the report.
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

# One more RVZ variant at a chunk size *larger* than 2 MB.
#
# IMPORTANT: contrary to what an earlier draft of this generator assumed,
# -b 2097152 does NOT exercise the multi-exception-list-per-chunk path.
# WiaReader's m_excListsPerChunk is max(1, chunk_size / 2097152) (2097152 ==
# VolumeWii::GROUP_TOTAL_SIZE, the 2 MB hash-group size): at exactly 2097152
# that ratio is 1, same as every 128 KB-chunk file in the natural corpus. It
# only exceeds 1 once chunk_size is *strictly greater than* 2 MB. 4 MB is the
# smallest such value that is both a valid RVZ block size (a power of two)
# and a valid WIA one (a multiple of 2 MB). Use a source with partitions;
# dolphin-tool may warn that this block size is not ideal for performance.
echo "rvz  zstd  4194304 (m_excListsPerChunk > 1)"
dolphin-tool convert -u "$USERDIR" -f rvz -c zstd -l 5 -b 4194304 \
	-i "$SRC" -o "$OUT/matrix-rvz-zstd-4194304.rvz"

echo "generated $(ls -1 "$OUT" | grep -c '\.\(rvz\|wia\)$') variants in $OUT"
