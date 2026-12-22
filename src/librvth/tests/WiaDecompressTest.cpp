/***************************************************************************
 * RVT-H Tool (librvth/tests)                                              *
 * WiaDecompressTest.cpp: WIA/RVZ codec dispatch tests.                    *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "librvth/reader/WiaDecompressor.hpp"
#include "librvth/reader/wia_structs.h"
#include "config.librvth.h"
#include <gtest/gtest.h>
#include <array>
#include <vector>
#include <cstring>
#include <cerrno>
#include <cstdio>

#ifdef HAVE_ZSTD
#  include <zstd.h>
#endif
#ifdef HAVE_BZIP2
#  include <bzlib.h>
#endif
#ifdef HAVE_LZMA
#  include <lzma.h>
#endif

namespace {

// Compressible, non-trivial payload: repeating pattern plus a counter so a
// codec that silently truncates or zero-fills cannot pass.
static std::vector<uint8_t> makePayload(size_t size)
{
	std::vector<uint8_t> v(size);
	for (size_t i = 0; i < size; i++) {
		v[i] = static_cast<uint8_t>((i * 7) ^ (i >> 8));
	}
	return v;
}

TEST(WiaDecompressTest, NoneIsPassthrough)
{
	const auto payload = makePayload(4096);
	std::vector<uint8_t> out(payload.size());
	const size_t n = WiaDecompressor::decompress(WIA_CODEC_NONE,
		payload.data(), payload.size(), out.data(), out.size(), nullptr, 0);
	ASSERT_EQ(payload.size(), n);
	EXPECT_EQ(0, memcmp(payload.data(), out.data(), payload.size()));
}

// PURGE is deliberately unsupported: dolphin-tool cannot produce a
// PURGE-codec file (it is not one of its `-c` choices), so a decoder for it
// could never be validated against real or generatable test material. It
// must fall through to the same "unavailable codec" handling as an unknown
// or not-compiled-in one -- see WiaDecompressor.hpp.
TEST(WiaDecompressTest, PurgeIsUnsupported)
{
	std::array<uint8_t, 16> in{}, out{};
	errno = 0;
	EXPECT_EQ(0U, WiaDecompressor::decompress(WIA_CODEC_PURGE,
		in.data(), in.size(), out.data(), out.size(), nullptr, 0));
	EXPECT_NE(0, errno);
}

TEST(WiaDecompressTest, UnknownCodecFails)
{
	std::array<uint8_t, 16> in{}, out{};
	errno = 0;
	EXPECT_EQ(0U, WiaDecompressor::decompress(0xFFFFFFFFU,
		in.data(), in.size(), out.data(), out.size(), nullptr, 0));
	EXPECT_NE(0, errno);
}

#ifdef HAVE_ZSTD
TEST(WiaDecompressTest, ZstdRoundTrip)
{
	// Compress with libzstd directly, decompress through our dispatcher.
	const auto payload = makePayload(256 * 1024);
	std::vector<uint8_t> comp(ZSTD_compressBound(payload.size()));
	const size_t comp_size = ZSTD_compress(comp.data(), comp.size(),
		payload.data(), payload.size(), 5);
	ASSERT_FALSE(ZSTD_isError(comp_size));

	std::vector<uint8_t> out(payload.size());
	const size_t n = WiaDecompressor::decompress(WIA_CODEC_ZSTD,
		comp.data(), comp_size, out.data(), out.size(), nullptr, 0);
	ASSERT_EQ(payload.size(), n);
	EXPECT_EQ(0, memcmp(payload.data(), out.data(), payload.size()));
}

TEST(WiaDecompressTest, ZstdTruncatedInputFails)
{
	const auto payload = makePayload(65536);
	std::vector<uint8_t> comp(ZSTD_compressBound(payload.size()));
	const size_t comp_size = ZSTD_compress(comp.data(), comp.size(),
		payload.data(), payload.size(), 5);
	ASSERT_FALSE(ZSTD_isError(comp_size));

	std::vector<uint8_t> out(payload.size());
	errno = 0;
	// Feed only half the compressed stream.
	EXPECT_EQ(0U, WiaDecompressor::decompress(WIA_CODEC_ZSTD,
		comp.data(), comp_size / 2, out.data(), out.size(), nullptr, 0));
	EXPECT_NE(0, errno);
}
#endif /* HAVE_ZSTD */

#ifdef HAVE_BZIP2
TEST(WiaDecompressTest, Bzip2RoundTrip)
{
	// Compress with libbz2 directly, decompress through our dispatcher.
	const auto payload = makePayload(256 * 1024);
	std::vector<uint8_t> comp(payload.size() + payload.size() / 100 + 600);
	unsigned int comp_size = static_cast<unsigned int>(comp.size());
	const int cret = BZ2_bzBuffToBuffCompress(
		reinterpret_cast<char*>(comp.data()), &comp_size,
		reinterpret_cast<char*>(const_cast<uint8_t*>(payload.data())),
		static_cast<unsigned int>(payload.size()), 9, 0, 0);
	ASSERT_EQ(BZ_OK, cret);

	std::vector<uint8_t> out(payload.size());
	const size_t n = WiaDecompressor::decompress(WIA_CODEC_BZIP2,
		comp.data(), comp_size, out.data(), out.size(), nullptr, 0);
	ASSERT_EQ(payload.size(), n);
	EXPECT_EQ(0, memcmp(payload.data(), out.data(), payload.size()));
}

TEST(WiaDecompressTest, Bzip2TruncatedInputFails)
{
	const auto payload = makePayload(65536);
	std::vector<uint8_t> comp(payload.size() + payload.size() / 100 + 600);
	unsigned int comp_size = static_cast<unsigned int>(comp.size());
	const int cret = BZ2_bzBuffToBuffCompress(
		reinterpret_cast<char*>(comp.data()), &comp_size,
		reinterpret_cast<char*>(const_cast<uint8_t*>(payload.data())),
		static_cast<unsigned int>(payload.size()), 9, 0, 0);
	ASSERT_EQ(BZ_OK, cret);

	std::vector<uint8_t> out(payload.size());
	errno = 0;
	EXPECT_EQ(0U, WiaDecompressor::decompress(WIA_CODEC_BZIP2,
		comp.data(), comp_size / 2, out.data(), out.size(), nullptr, 0));
	EXPECT_NE(0, errno);
}
#endif /* HAVE_BZIP2 */

#ifdef HAVE_LZMA
namespace {

// LZMA2 dictionary size decoding, per the WIA/RVZ format.
// (Mirrors Dolphin's LZMA2DictionarySize().)
static uint32_t lzma2DictionarySize(uint8_t p)
{
	return (static_cast<uint32_t>(2) | (p & 1)) << (p / 2 + 11);
}

/**
 * Compress a payload with a raw (headerless) LZMA1/LZMA2 stream, exactly as
 * WIA/RVZ files store their data, and produce the compressor_data bytes the
 * same way WiaHeader2_t carries them. Mirrors Dolphin's LZMACompressor.
 */
static void lzmaRawCompress(bool lzma2, const std::vector<uint8_t> &payload,
	std::vector<uint8_t> *comp, size_t *comp_size,
	uint8_t compressor_data[7], uint8_t *compressor_data_size)
{
	lzma_options_lzma options = {};
	ASSERT_TRUE(lzma_lzma_preset(&options, 6) == 0);

	if (!lzma2) {
		*compressor_data_size = 5;
		ASSERT_LT(options.lc, 9U);
		ASSERT_LT(options.lp, 5U);
		ASSERT_LT(options.pb, 5U);
		compressor_data[0] = static_cast<uint8_t>(
			(options.pb * 5 + options.lp) * 9 + options.lc);
		memcpy(compressor_data + 1, &options.dict_size, sizeof(uint32_t));
	} else {
		*compressor_data_size = 1;
		uint8_t encoded_dict_size = 0;
		while (encoded_dict_size < 40 &&
			options.dict_size > lzma2DictionarySize(encoded_dict_size))
		{
			encoded_dict_size++;
		}
		compressor_data[0] = encoded_dict_size;
	}

	lzma_filter filters[2];
	filters[0].id = lzma2 ? LZMA_FILTER_LZMA2 : LZMA_FILTER_LZMA1;
	filters[0].options = &options;
	filters[1].id = LZMA_VLI_UNKNOWN;
	filters[1].options = nullptr;

	comp->resize(payload.size() + payload.size() / 2 + 4096);
	*comp_size = 0;
	const lzma_ret ret = lzma_raw_buffer_encode(filters, nullptr,
		payload.data(), payload.size(), comp->data(), comp_size, comp->size());
	ASSERT_EQ(LZMA_OK, ret);
}

}  // namespace

TEST(WiaDecompressTest, LzmaRoundTrip)
{
	const auto payload = makePayload(256 * 1024);
	std::vector<uint8_t> comp;
	size_t comp_size = 0;
	uint8_t compressor_data[7] = {};
	uint8_t compressor_data_size = 0;
	lzmaRawCompress(false, payload, &comp, &comp_size,
		compressor_data, &compressor_data_size);

	std::vector<uint8_t> out(payload.size());
	const size_t n = WiaDecompressor::decompress(WIA_CODEC_LZMA,
		comp.data(), comp_size, out.data(), out.size(),
		compressor_data, compressor_data_size);
	ASSERT_EQ(payload.size(), n);
	EXPECT_EQ(0, memcmp(payload.data(), out.data(), payload.size()));
}

TEST(WiaDecompressTest, LzmaTruncatedInputFails)
{
	const auto payload = makePayload(65536);
	std::vector<uint8_t> comp;
	size_t comp_size = 0;
	uint8_t compressor_data[7] = {};
	uint8_t compressor_data_size = 0;
	lzmaRawCompress(false, payload, &comp, &comp_size,
		compressor_data, &compressor_data_size);

	std::vector<uint8_t> out(payload.size());
	errno = 0;
	EXPECT_EQ(0U, WiaDecompressor::decompress(WIA_CODEC_LZMA,
		comp.data(), comp_size / 2, out.data(), out.size(),
		compressor_data, compressor_data_size));
	EXPECT_NE(0, errno);
}

TEST(WiaDecompressTest, Lzma2RoundTrip)
{
	const auto payload = makePayload(256 * 1024);
	std::vector<uint8_t> comp;
	size_t comp_size = 0;
	uint8_t compressor_data[7] = {};
	uint8_t compressor_data_size = 0;
	lzmaRawCompress(true, payload, &comp, &comp_size,
		compressor_data, &compressor_data_size);

	std::vector<uint8_t> out(payload.size());
	const size_t n = WiaDecompressor::decompress(WIA_CODEC_LZMA2,
		comp.data(), comp_size, out.data(), out.size(),
		compressor_data, compressor_data_size);
	ASSERT_EQ(payload.size(), n);
	EXPECT_EQ(0, memcmp(payload.data(), out.data(), payload.size()));
}
#endif /* HAVE_LZMA */

TEST(WiaDecompressTest, AvailabilityIsConsistentWithBuild)
{
#ifdef HAVE_ZSTD
	EXPECT_TRUE(WiaDecompressor::isAvailable(WIA_CODEC_ZSTD));
#else
	EXPECT_FALSE(WiaDecompressor::isAvailable(WIA_CODEC_ZSTD));
#endif
#ifdef HAVE_BZIP2
	EXPECT_TRUE(WiaDecompressor::isAvailable(WIA_CODEC_BZIP2));
#else
	EXPECT_FALSE(WiaDecompressor::isAvailable(WIA_CODEC_BZIP2));
#endif
#ifdef HAVE_LZMA
	EXPECT_TRUE(WiaDecompressor::isAvailable(WIA_CODEC_LZMA));
	EXPECT_TRUE(WiaDecompressor::isAvailable(WIA_CODEC_LZMA2));
#else
	EXPECT_FALSE(WiaDecompressor::isAvailable(WIA_CODEC_LZMA));
	EXPECT_FALSE(WiaDecompressor::isAvailable(WIA_CODEC_LZMA2));
#endif
	EXPECT_TRUE(WiaDecompressor::isAvailable(WIA_CODEC_NONE));
	// PURGE is deliberately unsupported (see WiaDecompressor.hpp) --
	// unavailable regardless of what's compiled in.
	EXPECT_FALSE(WiaDecompressor::isAvailable(WIA_CODEC_PURGE));
	EXPECT_FALSE(WiaDecompressor::isAvailable(0xFFFFFFFFU));
}

}  // namespace

#ifdef _MSC_VER
# define RVTH_CDECL __cdecl
#else
# define RVTH_CDECL
#endif

/**
 * Test suite main function.
 */
int RVTH_CDECL main(int argc, char *argv[])
{
	fprintf(stderr, "librvth test suite: WIA/RVZ codec dispatch tests.\n\n");
	fflush(nullptr);

	// coverity[fun_call_w_exception]: uncaught exceptions cause nonzero exit anyway, so don't warn.
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
