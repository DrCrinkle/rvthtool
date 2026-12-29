/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaDecompressor.hpp: WIA/RVZ codec dispatch.                            *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#pragma once

#include <stdint.h>
#include <stddef.h>

/**
 * WIA/RVZ codec dispatch.
 *
 * Decompresses a single container chunk using whichever stream codec the
 * WIA/RVZ format specifies (see WiaCodec_e in wia_structs.h). This class
 * has no knowledge of disc layout, file I/O, or container parsing -- it
 * only knows how to turn a compressed buffer into a decompressed one.
 *
 * PURGE is deliberately unsupported: dolphin-tool cannot produce a
 * PURGE-codec file (it is not one of its `-c` choices), so a decoder for it
 * could never be validated against real or generatable test material.
 * Shipping unvalidated parsing code that feeds real RVT-H hardware is worse
 * than refusing the format. isAvailable(WIA_CODEC_PURGE) returns false, and
 * WiaReader rejects any file declaring it at construction time.
 */
class WiaDecompressor
{
public:
	/**
	 * Is a given codec available in this build?
	 * @param codec	[in] WiaCodec_e value.
	 * @return True if supported; false if not (unknown, or not compiled in).
	 */
	static bool isAvailable(uint32_t codec);

	/**
	 * Decompress a single chunk.
	 * @param codec			[in] WiaCodec_e value.
	 * @param in			[in] Compressed data.
	 * @param in_size		[in] Size of in, in bytes.
	 * @param out			[out] Decompressed data buffer.
	 * @param out_size		[in] Size of out, in bytes.
	 * @param compressor_data	[in] Codec setup bytes from WiaHeader2_t
	 *				(LZMA/LZMA2 properties); nullptr for other codecs.
	 * @param compressor_data_size	[in] Size of compressor_data, in bytes.
	 * @return Number of bytes written to out, or 0 on error (errno set).
	 */
	static size_t decompress(uint32_t codec,
		const uint8_t *in, size_t in_size,
		uint8_t *out, size_t out_size,
		const uint8_t *compressor_data, size_t compressor_data_size);
};
