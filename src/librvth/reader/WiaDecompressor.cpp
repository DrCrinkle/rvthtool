/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaDecompressor.cpp: WIA/RVZ codec dispatch.                            *
 *                                                                         *
 * Portions adapted from Dolphin (GPL-2.0-or-later):                      *
 * Source/Core/DiscIO/WIACompression.cpp @ 66d8a892203d76a1f7349ed07526089b828e3835 *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "WiaDecompressor.hpp"
#include "wia_structs.h"
#include "config.librvth.h"

// Common
#include "libwiicrypto/common.h"
#include "libwiicrypto/byteswap.h"

#include <cerrno>
#include <cstring>

#ifdef HAVE_ZSTD
#  include <zstd.h>
#endif
#ifdef HAVE_BZIP2
#  include <bzlib.h>
#endif
#ifdef HAVE_LZMA
#  include <lzma.h>
#endif

#ifdef HAVE_LZMA
namespace {

/**
 * Decode a WIA/RVZ LZMA2 dictionary size byte.
 * Transcribed from Dolphin's LZMA2DictionarySize()
 * (Source/Core/DiscIO/WIACompression.cpp).
 * @param p	[in] Encoded dictionary size byte.
 * @return Decoded dictionary size, in bytes.
 */
uint32_t lzma2DictionarySize(uint8_t p)
{
	return (static_cast<uint32_t>(2) | (p & 1)) << (p / 2 + 11);
}

/**
 * Decompress a single WIA/RVZ LZMA1 or LZMA2 chunk.
 *
 * WIA/RVZ stores raw (headerless) LZMA1/LZMA2 streams, with the codec
 * properties hoisted out into WiaHeader2_t.compressor_data. This function
 * builds an lzma_raw_decoder() filter chain from those properties --
 * transcribed from Dolphin's LZMADecompressor constructor and Decompress()
 * (Source/Core/DiscIO/WIACompression.cpp). lzma_stream_decoder() cannot be
 * used here: it expects .xz container framing that these files do not have.
 *
 * @param codec			[in] WIA_CODEC_LZMA or WIA_CODEC_LZMA2.
 * @param in			[in] Compressed data.
 * @param in_size		[in] Size of in, in bytes.
 * @param out			[out] Decompressed data buffer.
 * @param out_size		[in] Size of out, in bytes.
 * @param compressor_data	[in] LZMA/LZMA2 properties from WiaHeader2_t.
 * @param compressor_data_size	[in] Size of compressor_data, in bytes.
 * @return Number of bytes written to out, or 0 on error (errno set).
 */
size_t decompressLzma(uint32_t codec,
	const uint8_t *in, size_t in_size,
	uint8_t *out, size_t out_size,
	const uint8_t *compressor_data, size_t compressor_data_size)
{
	const bool lzma2 = (codec == WIA_CODEC_LZMA2);

	lzma_options_lzma options = {};
	options.preset_dict = nullptr;

	if (!lzma2 && compressor_data_size == 5) {
		// The dictionary size is stored as a 32-bit little-endian integer.
		// NOTE: This is one of the few little-endian fields in the format;
		// everything else in WIA/RVZ is big-endian.
		uint32_t dict_size;
		memcpy(&dict_size, compressor_data + 1, sizeof(dict_size));
		options.dict_size = le32_to_cpu(dict_size);

		const uint8_t d = compressor_data[0];
		if (d >= (9 * 5 * 5)) {
			errno = EINVAL;
			return 0;
		}
		options.lc = d % 9;
		const uint8_t e = d / 9;
		options.pb = e / 5;
		options.lp = e % 5;
	} else if (lzma2 && compressor_data_size == 1) {
		const uint8_t d = compressor_data[0];
		if (d > 40) {
			errno = EINVAL;
			return 0;
		}
		options.dict_size = (d == 40) ? 0xFFFFFFFFU : lzma2DictionarySize(d);
	} else {
		// Wrong compressor_data size for this codec.
		errno = EINVAL;
		return 0;
	}

	lzma_filter filters[2];
	filters[0].id = lzma2 ? LZMA_FILTER_LZMA2 : LZMA_FILTER_LZMA1;
	filters[0].options = &options;
	filters[1].id = LZMA_VLI_UNKNOWN;
	filters[1].options = nullptr;

	lzma_stream stream = LZMA_STREAM_INIT;
	if (lzma_raw_decoder(&stream, filters) != LZMA_OK) {
		errno = EIO;
		return 0;
	}

	stream.next_in = in;
	stream.avail_in = in_size;
	stream.next_out = out;
	stream.avail_out = out_size;

	lzma_ret ret;
	do {
		ret = lzma_code(&stream, LZMA_FINISH);
	} while (ret == LZMA_OK && stream.avail_out != 0);

	const size_t n = out_size - stream.avail_out;
	lzma_end(&stream);

	if (ret != LZMA_STREAM_END) {
		// Truncated/corrupt input, or output buffer too small.
		// Never return partially-decompressed data.
		errno = EIO;
		return 0;
	}
	return n;
}

}  // namespace
#endif /* HAVE_LZMA */

bool WiaDecompressor::isAvailable(uint32_t codec)
{
	switch (codec) {
		case WIA_CODEC_NONE:
			return true;
#ifdef HAVE_BZIP2
		case WIA_CODEC_BZIP2:	return true;
#endif
#ifdef HAVE_LZMA
		case WIA_CODEC_LZMA:	return true;
		case WIA_CODEC_LZMA2:	return true;
#endif
#ifdef HAVE_ZSTD
		case WIA_CODEC_ZSTD:	return true;
#endif
		default:
			return false;
	}
}

size_t WiaDecompressor::decompress(uint32_t codec,
	const uint8_t *in, size_t in_size,
	uint8_t *out, size_t out_size,
	const uint8_t *compressor_data, size_t compressor_data_size)
{
#ifndef HAVE_LZMA
	UNUSED(compressor_data);
	UNUSED(compressor_data_size);
#endif /* !HAVE_LZMA */

	if (!in || !out) {
		errno = EINVAL;
		return 0;
	}

	switch (codec) {
		case WIA_CODEC_NONE:
			if (in_size > out_size) {
				errno = ENOSPC;
				return 0;
			}
			memcpy(out, in, in_size);
			return in_size;

#ifdef HAVE_ZSTD
		case WIA_CODEC_ZSTD: {
			const size_t ret = ZSTD_decompress(out, out_size, in, in_size);
			if (ZSTD_isError(ret)) {
				errno = EIO;
				return 0;
			}
			return ret;
		}
#endif /* HAVE_ZSTD */

#ifdef HAVE_BZIP2
		case WIA_CODEC_BZIP2: {
			unsigned int dest_len = static_cast<unsigned int>(out_size);
			const int ret = BZ2_bzBuffToBuffDecompress(
				reinterpret_cast<char*>(out), &dest_len,
				const_cast<char*>(reinterpret_cast<const char*>(in)),
				static_cast<unsigned int>(in_size), 0, 0);
			if (ret != BZ_OK) {
				errno = EIO;
				return 0;
			}
			return dest_len;
		}
#endif /* HAVE_BZIP2 */

#ifdef HAVE_LZMA
		case WIA_CODEC_LZMA:
		case WIA_CODEC_LZMA2:
			return decompressLzma(codec, in, in_size, out, out_size,
				compressor_data, compressor_data_size);
#endif /* HAVE_LZMA */

		default:
			// Unknown codec, or a codec that was not compiled in.
			// Fail loudly: never return partially-correct data.
			errno = ENOTSUP;
			return 0;
	}
}
