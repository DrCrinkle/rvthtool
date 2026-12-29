/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaJunk.cpp: WIA/RVZ SDK junk data (Lagged Fibonacci) regenerator.      *
 *                                                                         *
 * Portions adapted from Dolphin (GPL-2.0-or-later):                      *
 * Source/Core/DiscIO/LaggedFibonacciGenerator.{h,cpp} @                  *
 * 66d8a892203d76a1f7349ed07526089b828e3835                               *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "WiaJunk.hpp"

// Common
#include "libwiicrypto/byteswap.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace {

// Constants transcribed from DiscIO::LaggedFibonacciGenerator.
constexpr size_t LFG_K = 521;
constexpr size_t LFG_J = 32;
constexpr size_t LFG_SEED_WORDS = WiaJunk::SEED_SIZE / sizeof(uint32_t);	// 17
constexpr size_t LFG_BUFFER_BYTES = LFG_K * sizeof(uint32_t);

/**
 * Lagged Fibonacci generator state, decoder-only.
 *
 * Transcribed from Dolphin's DiscIO::LaggedFibonacciGenerator
 * (Source/Core/DiscIO/LaggedFibonacciGenerator.cpp). Dolphin's class also
 * has GetSeed()/Reinitialize()/Backward(), which exist only so its RVZ
 * *encoder* can reconstruct a seed from existing junk bytes; a read-only
 * decoder never needs them, so they are omitted here.
 *
 * getBytes() extracts output bytes explicitly, one at a time, instead of
 * reinterpret_cast'ing m_buffer to uint8_t* and memcpy'ing (what Dolphin's
 * GetBytes() does). Dolphin only ships on little-endian hosts, so that
 * memcpy always reads m_buffer's words out least-significant-byte-first.
 * This codebase also supports big-endian hosts (libwiicrypto/byteorder.h),
 * where the same memcpy would read the words out most-significant-byte-
 * first instead -- silently producing different junk bytes. Explicit
 * per-byte extraction keeps the output identical to Dolphin's (i.e. to the
 * real disc data) on every host.
 */
class Lfg
{
public:
	// DiscIO::LaggedFibonacciGenerator::SetSeed(const u8*), plus the
	// Initialize(false) call SetSeed() makes.
	void setSeed(const uint8_t seed[WiaJunk::SEED_SIZE])
	{
		m_position_bytes = 0;

		// Dolphin loads each word via Common::swap32(const u8*), which
		// (on the little-endian hosts Dolphin ships on) is a big-endian
		// load. Do the equivalent portably: memcpy avoids unaligned-load
		// UB, be32_to_cpu() gives the same big-endian interpretation
		// regardless of host byte order.
		for (size_t i = 0; i < LFG_SEED_WORDS; i++) {
			uint32_t w;
			memcpy(&w, seed + i * sizeof(w), sizeof(w));
			m_buffer[i] = be32_to_cpu(w);
		}

		initialize();
	}

	// DiscIO::LaggedFibonacciGenerator::GetBytes().
	void getBytes(size_t count, uint8_t *out)
	{
		while (count > 0) {
			const size_t length = std::min(count, LFG_BUFFER_BYTES - m_position_bytes);

			for (size_t i = 0; i < length; i++) {
				const size_t byte_index = m_position_bytes + i;
				const size_t word = byte_index / sizeof(uint32_t);
				const unsigned int shift = static_cast<unsigned int>(byte_index % sizeof(uint32_t)) * 8;
				out[i] = static_cast<uint8_t>(m_buffer[word] >> shift);
			}

			m_position_bytes += length;
			count -= length;
			out += length;

			if (m_position_bytes == LFG_BUFFER_BYTES) {
				forward();
				m_position_bytes = 0;
			}
		}
	}

	// DiscIO::LaggedFibonacciGenerator::Forward(size_t): advances the
	// internal state like getBytes(), but without outputting data.
	void skip(size_t count)
	{
		m_position_bytes += count;
		while (m_position_bytes >= LFG_BUFFER_BYTES) {
			forward();
			m_position_bytes -= LFG_BUFFER_BYTES;
		}
	}

private:
	// DiscIO::LaggedFibonacciGenerator::Initialize(check_existing_data=false).
	// The check_existing_data branch (used by Dolphin's encoder to verify a
	// seed reconstruction) is omitted; a decoder is always generating fresh
	// output, never verifying existing bytes.
	void initialize()
	{
		for (size_t i = LFG_SEED_WORDS; i < LFG_K; i++) {
			m_buffer[i] = (m_buffer[i - 17] << 23) ^ (m_buffer[i - 16] >> 9) ^ m_buffer[i - 1];
		}

		// "Instead of doing the 'shift by 18 instead of 16' oddity when
		// actually outputting the data, we can do the shifting (and
		// byteswapping) at this point to make the output code simpler."
		// -- Dolphin's comment on this same step. Common::swap32(u32) is a
		// pure numeric byte-reversal of the value (not a memory-layout
		// trick), so it is host-endianness-independent; __swab32() is the
		// equivalent already provided by libwiicrypto/byteswap.h.
		for (uint32_t &x : m_buffer) {
			const uint32_t shifted = (x & 0xFF00FFFFU) | ((x >> 2) & 0x00FF0000U);
			x = __swab32(shifted);
		}

		for (int i = 0; i < 4; i++)
			forward();
	}

	// DiscIO::LaggedFibonacciGenerator::Forward() (no args).
	void forward()
	{
		for (size_t i = 0; i < LFG_J; i++)
			m_buffer[i] ^= m_buffer[i + LFG_K - LFG_J];
		for (size_t i = LFG_J; i < LFG_K; i++)
			m_buffer[i] ^= m_buffer[i - LFG_J];
	}

	std::array<uint32_t, LFG_K> m_buffer{};
	size_t m_position_bytes = 0;
};

}  // namespace

namespace WiaJunk {

void lfg(uint8_t *buf, size_t size, const uint8_t seed[SEED_SIZE], size_t skip_bytes)
{
	Lfg gen;
	gen.setSeed(seed);
	gen.skip(skip_bytes);
	gen.getBytes(size, buf);
}

void generate(uint8_t *buf, size_t size, const uint8_t seed[SEED_SIZE], uint64_t offset)
{
	// See WiaJunk.hpp: this modulus is intrinsic to how Dolphin's
	// RVZPackDecompressor resumes junk generation mid-region
	// (WIACompression.cpp: m_lfg.Forward(m_data_offset % BLOCK_SIZE),
	// BLOCK_SIZE == 0x8000), not disc layout the caller must track.
	constexpr uint64_t BLOCK_SIZE = 0x8000;
	lfg(buf, size, seed, static_cast<size_t>(offset % BLOCK_SIZE));
}

}  // namespace WiaJunk
