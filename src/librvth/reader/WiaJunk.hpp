/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaJunk.hpp: WIA/RVZ SDK junk data (Lagged Fibonacci) regenerator.      *
 *                                                                         *
 * Portions adapted from Dolphin (GPL-2.0-or-later):                      *
 * Source/Core/DiscIO/LaggedFibonacciGenerator.{h,cpp} @                  *
 * 66d8a892203d76a1f7349ed07526089b828e3835                               *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#pragma once

#include <stdint.h>
#include <stddef.h>

/**
 * WIA/RVZ SDK junk data regenerator.
 *
 * RVZ (and, for junk-heavy titles, WIA) achieve much of their compression by
 * discarding the SDK padding ("junk data") that fills unused regions of a
 * GameCube/Wii disc, storing only a 17-word Lagged Fibonacci seed in place
 * of the actual bytes. Reconstructing a byte-exact image requires
 * regenerating that padding with the same generator Nintendo's SDK (and,
 * transcribed here, Dolphin) used.
 *
 * This is a pair of pure functions: no state, no I/O, no disc-layout
 * knowledge beyond the one constant (junk seeds are always emitted at
 * 0x8000-byte-aligned boundaries) that Dolphin's own decoder bakes into the
 * seed-to-offset relationship. Callers are responsible for locating and
 * extracting the seed bytes and the effective offset from the WIA/RVZ
 * container; see wia_structs.h and WiaDecompressor.
 */
namespace WiaJunk {

/**
 * Size of a stored Lagged Fibonacci seed, in bytes.
 * 17 uint32_t words, big-endian as stored on disk.
 * (DiscIO::LaggedFibonacciGenerator::SEED_SIZE * sizeof(uint32_t) in Dolphin.)
 */
constexpr size_t SEED_SIZE = 68;

/**
 * Fill buf with `size` bytes of Lagged Fibonacci output for the given seed,
 * discarding (i.e. advancing past, without writing) the first `skip_bytes`
 * of the stream.
 *
 * Generating N bytes in one call and generating the same N bytes split
 * across several calls with increasing skip_bytes always produce identical
 * output -- this is what makes partial/resumed reads of a junk region
 * correct.
 *
 * @param buf		[out] Output buffer.
 * @param size		[in] Number of bytes to write to buf.
 * @param seed		[in] Lagged Fibonacci seed. SEED_SIZE bytes,
 *			17 big-endian uint32_t words, as stored on disk.
 * @param skip_bytes	[in] Number of bytes of generator output to discard
 *			before the first byte written to buf.
 */
void lfg(uint8_t *buf, size_t size, const uint8_t seed[SEED_SIZE], size_t skip_bytes);

/**
 * Fill buf with `size` bytes of SDK junk data for decompressed-stream byte
 * `offset`, using the given seed.
 *
 * This is the function WIA/RVZ readers call: it is exactly
 * lfg(buf, size, seed, offset % 0x8000). The 0x8000 modulus is not disc
 * layout the caller needs to know about -- it is intrinsic to how Dolphin's
 * RVZPackDecompressor resumes junk generation mid-region (see
 * WIACompression.cpp's RVZPackDecompressor::Decompress(), which forwards
 * its LaggedFibonacciGenerator by data_offset % BLOCK_SIZE, BLOCK_SIZE ==
 * 0x8000, immediately after seeding).
 *
 * @param buf		[out] Output buffer.
 * @param size		[in] Number of bytes to write to buf.
 * @param seed		[in] Lagged Fibonacci seed. SEED_SIZE bytes,
 *			17 big-endian uint32_t words, as stored on disk
 *			immediately after a junk-flagged RVZ group-data
 *			length field.
 * @param offset	[in] Byte offset, within the decompressed stream,
 *			of buf[0].
 */
void generate(uint8_t *buf, size_t size, const uint8_t seed[SEED_SIZE], uint64_t offset);

}  // namespace WiaJunk
