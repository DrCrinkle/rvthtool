/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * wia_structs.h: WIA/RVZ disc image data structures.                      *
 *                                                                         *
 * Portions adapted from Dolphin (GPL-2.0-or-later):                      *
 * Source/Core/DiscIO/WIABlob.h @ 66d8a892203d76a1f7349ed07526089b828e3835 *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

// NOTE: This file defines the on-disk WIA/RVZ structs, transcribed from
// Dolphin's Source/Core/DiscIO/WIABlob.h. See docs/WiaAndRvz.md in the
// Dolphin repository for the full format description.
//
// All multi-byte fields are big-endian, as stored on disk, and are left
// unswapped here. Callers must use be32_to_cpu() / be64_to_cpu() from
// libwiicrypto/byteswap.h to interpret them.

#pragma once

#include <stdint.h>
#include "libwiicrypto/common.h"

#ifdef __cplusplus
extern "C" {
#endif

#pragma pack(1)

// WIA/RVZ magic numbers, as big-endian uint32_t.
// On disk: 'W','I','A',0x01 and 'R','V','Z',0x01.
#define WIA_MAGIC 0x57494101U
#define RVZ_MAGIC 0x52565A01U

/**
 * WIA/RVZ compression method, as stored in WiaHeader2_t.compression_type.
 */
typedef enum {
	WIA_CODEC_NONE	= 0,
	WIA_CODEC_PURGE	= 1,
	WIA_CODEC_BZIP2	= 2,
	WIA_CODEC_LZMA	= 3,
	WIA_CODEC_LZMA2	= 4,
	WIA_CODEC_ZSTD	= 5,
} WiaCodec_e;

/**
 * WIA/RVZ header 1. Located at offset 0 in the file.
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaHeader1_t {
	uint32_t magic;			// [0x000] WIA_MAGIC or RVZ_MAGIC.
	uint32_t version;		// [0x004] Version.
	uint32_t version_compatible;	// [0x008] Minimum version this file is compatible with.
	uint32_t header_2_size;		// [0x00C] Size of WiaHeader2_t, in bytes.
	uint8_t header_2_hash[20];	// [0x010] SHA-1 hash of header 2.
	uint64_t iso_file_size;		// [0x024] Size of the decompressed ISO image, in bytes.
	uint64_t wia_file_size;		// [0x02C] Size of this WIA/RVZ file, in bytes.
	uint8_t header_1_hash[20];	// [0x034] SHA-1 hash of this header. (up to this field)
} WiaHeader1_t;
ASSERT_STRUCT(WiaHeader1_t, 0x48);

/**
 * WIA/RVZ header 2. Immediately follows WiaHeader1_t.
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaHeader2_t {
	uint32_t disc_type;			// [0x000] Disc type. (1 == GameCube, 2 == Wii)
	uint32_t compression_type;		// [0x004] Compression method. See WiaCodec_e.
	int32_t compression_level;		// [0x008] Compression level. (informative only; signed)
	uint32_t chunk_size;			// [0x00C] Data chunk size, in bytes.

	uint8_t disc_header[0x80];		// [0x010] Disc header. (raw, first 0x80 bytes of the disc image)

	uint32_t number_of_partition_entries;	// [0x090] Number of WiaPartitionEntry_t entries.
	uint32_t partition_entry_size;		// [0x094] Size of a single WiaPartitionEntry_t.
	uint64_t partition_entries_offset;	// [0x098] Offset of the WiaPartitionEntry_t array.
	uint8_t partition_entries_hash[20];	// [0x0A0] SHA-1 hash of the WiaPartitionEntry_t array.

	uint32_t number_of_raw_data_entries;	// [0x0B4] Number of WiaRawDataEntry_t entries.
	uint64_t raw_data_entries_offset;	// [0x0B8] Offset of the WiaRawDataEntry_t array.
	uint32_t raw_data_entries_size;	// [0x0C0] Size of the WiaRawDataEntry_t array, in bytes.

	uint32_t number_of_group_entries;	// [0x0C4] Number of group entries. (WiaGroupEntry_t / WiaRvzGroupEntry_t)
	uint64_t group_entries_offset;		// [0x0C8] Offset of the group entry array.
	uint32_t group_entries_size;		// [0x0D0] Size of the group entry array, in bytes.

	uint8_t compressor_data_size;		// [0x0D4] Size of compressor_data actually used.
	uint8_t compressor_data[7];		// [0x0D5] Compression-method-specific parameters.
} WiaHeader2_t;
ASSERT_STRUCT(WiaHeader2_t, 0xDC);

/**
 * WIA/RVZ partition data entry. Describes one encrypted or decrypted
 * region within a partition (there are always exactly two per partition:
 * the encrypted region and, optionally, the decrypted region).
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaPartitionDataEntry_t {
	uint32_t first_sector;		// [0x000] First sector of this region, relative to the partition.
	uint32_t number_of_sectors;	// [0x004] Number of sectors in this region.
	uint32_t group_index;		// [0x008] Index of the first group entry for this region.
	uint32_t number_of_groups;	// [0x00C] Number of group entries for this region.
} WiaPartitionDataEntry_t;
ASSERT_STRUCT(WiaPartitionDataEntry_t, 0x10);

/**
 * WIA/RVZ partition entry. One per Wii partition on the disc.
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaPartitionEntry_t {
	// [0x000] The partition's *decrypted* title key, stored in the clear.
	// Use it directly as the AES-128 key; do NOT decrypt it with the common key.
	// (Dolphin writes ticket.GetTitleKey() here and feeds it straight to
	//  AES::CreateContextDecrypt(). See WIABlob.cpp:1031 and :1335.)
	uint8_t partition_key[16];
	WiaPartitionDataEntry_t data_entries[2];	// [0x010] [0]: encrypted region; [1]: decrypted region (if any).
} WiaPartitionEntry_t;
ASSERT_STRUCT(WiaPartitionEntry_t, 0x30);

/**
 * WIA/RVZ raw data entry. Describes one region of the disc image that is
 * not part of a Wii partition.
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaRawDataEntry_t {
	uint64_t data_offset;		// [0x000] Offset of this region within the decompressed ISO image.
	uint64_t data_size;		// [0x008] Size of this region, in bytes.
	uint32_t group_index;		// [0x010] Index of the first group entry for this region.
	uint32_t number_of_groups;	// [0x014] Number of group entries for this region.
} WiaRawDataEntry_t;
ASSERT_STRUCT(WiaRawDataEntry_t, 0x18);

/**
 * WIA group entry. Used when the container magic is WIA_MAGIC.
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaGroupEntry_t {
	uint32_t data_offset;	// [0x000] Offset of the compressed data, >> 2.
	uint32_t data_size;	// [0x004] Size of the compressed data, in bytes.
} WiaGroupEntry_t;
ASSERT_STRUCT(WiaGroupEntry_t, 0x08);

/**
 * RVZ group entry. Used when the container magic is RVZ_MAGIC.
 * All fields are in big-endian.
 */
typedef struct PACKED _WiaRvzGroupEntry_t {
	uint32_t data_offset;		// [0x000] Offset of the data in the file, >> 2.

	// [0x004] Bit 31: set == this group is compressed with the container's
	//         compression_type; clear == this group is stored uncompressed
	//         (treat it as WIA_CODEC_NONE regardless of the container type).
	//         Bits 0-30: on-disk size of the group, in bytes.
	//         A masked size of 0 means the group is entirely zero bytes --
	//         emit zeroes and do not read from the file at all.
	// Verified against Dolphin WIABlob.cpp:527-536 @ 66d8a89.
	uint32_t data_size;

	// [0x008] Non-zero == the group's decompressed bytes are an RVZ *pack
	//         stream* (see WiaJunk / the pack decoder), and this is the size
	//         of that stream. Zero == the decompressed bytes are plain data.
	uint32_t rvz_packed_size;
} WiaRvzGroupEntry_t;
ASSERT_STRUCT(WiaRvzGroupEntry_t, 0x0C);

#pragma pack()

#ifdef __cplusplus
}
#endif
