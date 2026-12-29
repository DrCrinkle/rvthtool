/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaPartitionRebuilder.hpp: Wii partition raw-sector reconstruction.      *
 *                                                                         *
 * Portions adapted from Dolphin (GPL-2.0-or-later):                       *
 * Source/Core/DiscIO/VolumeWii.cpp (HashGroup(), EncryptGroup()),         *
 * Source/Core/DiscIO/WIABlob.cpp (ApplyHashExceptions(),                  *
 * Chunk::HandleExceptions(), Chunk::GetHashExceptions()) @                *
 * 66d8a892203d76a1f7349ed07526089b828e3835                                *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#pragma once

#include <stdint.h>
#include <stddef.h>

#include "libwiicrypto/aesw.h"
#include "libwiicrypto/common.h"
#include "libwiicrypto/wii_sector.h"

// C++ STL classes
#include <memory>
#include <vector>

/**
 * A single hash-tree exception, as stored in a WIA/RVZ chunk's exception
 * list, but with the offset converted to host byte order and rebased onto
 * the start of the 2 MB hash group's 64 concatenated hash blocks.
 *
 * On disk this is WIABlob.h's HashExceptionEntry: a big-endian uint16_t
 * offset followed by a 20-byte SHA-1. The stored offset is relative to the
 * start of the *chunk's* hash blocks, so a reader that assembles a 2 MB
 * group out of several smaller chunks has to add each chunk's position
 * within the group (Dolphin's `additional_offset`) before use.
 */
struct WiaHashException {
	uint16_t offset;	// byte offset within the group's 64 * 0x400 hash blocks
	uint8_t hash[RVL_SHA1_DIGEST_SIZE];
};

/**
 * Reconstructs raw (hashed and encrypted) Wii disc sectors from the
 * hash-stripped, decrypted partition data that WIA/RVZ stores.
 *
 * This is the inverse of what verify.cpp does in the checking direction:
 * RVZ throws away every sector's 0x400-byte hash block, so serving a raw
 * sector means recomputing the H0/H1/H2 tree over a whole 2 MB group,
 * re-applying whatever hashes the container recorded as exceptions, and
 * AES-128-CBC encrypting both halves of each sector with the partition's
 * title key.
 *
 * NOTE: The H3 table is deliberately NOT handled here. Despite what an
 * earlier draft of the plan said, a Wii sector's hash block contains only
 * H0/H1/H2 plus padding (see Wii_Disc_Hashes_t, and Dolphin's
 * VolumeWii::HashBlock, which is likewise H3-free). The H3 table lives in
 * the partition's unencrypted header area, which WIA/RVZ stores as ordinary
 * raw data -- there is nothing to splice in.
 *
 * One instance is tied to one partition, because it owns that partition's
 * AES key schedule.
 */
class WiaPartitionRebuilder
{
public:
	// Wii sector geometry. (Dolphin: VolumeWii::BLOCK_*, BLOCKS_PER_GROUP)
	static constexpr size_t BLOCKS_PER_GROUP	= 64;
	static constexpr size_t BLOCK_HEADER_SIZE	= 0x400;
	static constexpr size_t BLOCK_DATA_SIZE		= 0x7C00;
	static constexpr size_t BLOCK_TOTAL_SIZE	= BLOCK_HEADER_SIZE + BLOCK_DATA_SIZE;

	// Bytes of hash-stripped user data per 2 MB group: 64 sectors * 0x7C00.
	static constexpr size_t GROUP_STRIPPED_SIZE	= BLOCKS_PER_GROUP * BLOCK_DATA_SIZE;
	// Bytes of raw encrypted output per group: 64 sectors * 0x8000.
	static constexpr size_t GROUP_RAW_SIZE		= BLOCKS_PER_GROUP * BLOCK_TOTAL_SIZE;
	// Bytes of hash blocks per 2 MB group: 64 * 0x400. Exception offsets
	// are indices into this space.
	static constexpr size_t GROUP_HEADER_SIZE	= BLOCKS_PER_GROUP * BLOCK_HEADER_SIZE;

	/**
	 * Create a rebuilder for one partition.
	 * @param title_key	[in] The partition's decrypted title key, in the
	 *			clear. (WiaPartitionEntry_t::partition_key; it is
	 *			already decrypted, so it is used directly as the
	 *			AES-128 key.) 16 bytes.
	 */
	explicit WiaPartitionRebuilder(const uint8_t *title_key);
	~WiaPartitionRebuilder();

private:
	DISABLE_COPY(WiaPartitionRebuilder)

public:
	/**
	 * Was the rebuilder initialized successfully?
	 * @return True if usable; false if the AES context could not be set up.
	 */
	bool isOpen(void) const
	{
		return (m_aesw != nullptr);
	}

	/**
	 * Rebuild one 2 MB hash group.
	 *
	 * @param out			[out] GROUP_RAW_SIZE bytes of raw
	 *				encrypted sectors.
	 * @param in			[in] GROUP_STRIPPED_SIZE bytes of
	 *				decrypted, hash-stripped user data. Blocks
	 *				past the end of the partition must already
	 *				be zero-filled by the caller, exactly as
	 *				Dolphin's EncryptGroup() does.
	 * @param exceptions		[in] Hash-tree exceptions for this group,
	 *				with group-relative offsets. May be nullptr
	 *				if exception_count is 0.
	 * @param exception_count	[in] Number of entries in exceptions.
	 * @return True on success; false on error (errno set).
	 */
	bool rebuild(uint8_t *out, const uint8_t *in,
		const WiaHashException *exceptions, size_t exception_count);

	/**
	 * Parse a WIA/RVZ chunk's exception-list region.
	 *
	 * A chunk that carries partition data is prefixed by `list_count`
	 * exception lists, each a big-endian uint16_t count followed by that
	 * many 22-byte HashExceptionEntry records. Transcribed from Dolphin's
	 * Chunk::HandleExceptions() and Chunk::GetHashExceptions().
	 *
	 * @param data		[in] Start of the exception-list region.
	 * @param size		[in] Bytes available at data.
	 * @param list_count	[in] Number of exception lists present.
	 * @param align4	[in] True if the region is padded so that it ends
	 *			on a 4-byte boundary. This is the case only when
	 *			the lists are stored *uncompressed* (codec NONE or
	 *			PURGE), matching Dolphin's `align` argument.
	 * @param lists		[out] Parsed lists, offsets in host byte order.
	 *			Exactly list_count entries on success.
	 * @param region_size	[out] Total bytes of `data` consumed.
	 * @return True on success; false if the region is malformed or
	 *         truncated (errno set).
	 */
	static bool parseExceptionLists(const uint8_t *data, size_t size,
		uint32_t list_count, bool align4,
		std::vector<std::vector<WiaHashException> > *lists,
		size_t *region_size);

	/**
	 * On-disk size of a single HashExceptionEntry: a big-endian uint16_t
	 * offset plus a 20-byte SHA-1. (Dolphin asserts sizeof() == 0x16.)
	 */
	static constexpr size_t HASH_EXCEPTION_ENTRY_SIZE =
		sizeof(uint16_t) + RVL_SHA1_DIGEST_SIZE;

	/**
	 * Maximum on-disk size of a single exception list, in bytes.
	 * Used to size the decompression buffer for a chunk whose exception
	 * lists are stored inside the compressed stream, where the region's
	 * real size isn't known until it has been parsed.
	 * (Dolphin: Chunk::Chunk()'s MAX_SIZE_PER_EXCEPTION_LIST.)
	 */
	static constexpr size_t MAX_SIZE_PER_EXCEPTION_LIST =
		// Every 20-byte-aligned slot in a 0x400-byte hash block can be
		// excepted, for each of the 64 blocks in a group...
		((BLOCK_HEADER_SIZE + RVL_SHA1_DIGEST_SIZE - 1) / RVL_SHA1_DIGEST_SIZE)
			* BLOCKS_PER_GROUP * HASH_EXCEPTION_ENTRY_SIZE +
		// ...plus the list's own uint16_t count.
		sizeof(uint16_t);

private:
	AesCtx *m_aesw;

	// Scratch hash blocks for one group, 64 KB. Held as a member so
	// rebuild() doesn't allocate per call.
	std::unique_ptr<Wii_Disc_Hashes_t[]> m_hashes;
};
