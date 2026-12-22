/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaReader.hpp: WIA/RVZ disc image reader class.                         *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#pragma once

#include "Reader.hpp"
#include "wia_structs.h"
#include "WiaPartitionRebuilder.hpp"

// C++ STL classes
#include <array>
#include <memory>
#include <vector>

/**
 * WIA/RVZ disc image reader.
 *
 * Parses the WIA/RVZ container (both headers, with SHA-1 validation, and
 * the partition/raw-data/group entry tables) and serves reads of the whole
 * decompressed disc image: non-partition ("raw data") regions directly, and
 * Wii partition regions by rebuilding them (WiaPartitionRebuilder), since
 * WIA/RVZ stores partition data decrypted and with every sector's hash
 * block stripped.
 *
 * PURGE is deliberately unsupported -- dolphin-tool cannot produce a
 * PURGE-codec file, so a decoder for it could never be validated against
 * real or generatable test material. Such files are rejected at open.
 */
class WiaReader : public Reader
{
public:
	/**
	 * Create a WIA/RVZ reader for a disc image.
	 *
	 * NOTE: If lba_start == 0 and lba_len == 0, the entire file
	 * will be used.
	 *
	 * @param file		RefFile
	 * @param lba_start	[in] Starting LBA
	 * @param lba_len	[in] Length, in LBAs
	 */
	WiaReader(const RefFilePtr &file, uint32_t lba_start, uint32_t lba_len);

private:
	typedef Reader super;
	DISABLE_COPY(WiaReader)

public:
	/**
	 * Is a given disc image supported by the WIA/RVZ reader?
	 * @param sbuf	[in] Sector buffer. (first LBA of the disc)
	 * @param size	[in] Size of sbuf. (should be 512 or larger)
	 * @return True if supported; false if not.
	 */
	static bool isSupported(const uint8_t *sbuf, size_t size);

public:
	/** I/O functions **/

	/**
	 * Read data from the disc image.
	 * @param ptr		[out] Read buffer.
	 * @param lba_start	[in] Starting LBA.
	 * @param lba_len	[in] Length, in LBAs.
	 * @return Number of LBAs read, or 0 on error.
	 */
	uint32_t read(void *ptr, uint32_t lba_start, uint32_t lba_len) final;

private:
	/**
	 * Get the absolute file offset for a container-relative offset.
	 * Container-relative offsets (as stored in the header and entry
	 * tables) are relative to where the WIA/RVZ container itself
	 * begins in the underlying file, i.e. LBA_TO_BYTES(m_lba_start).
	 * @param off	[in] Container-relative byte offset.
	 * @return Absolute file offset.
	 */
	off64_t containerOffset(uint64_t off) const;

	/**
	 * One region of the decompressed disc image: either a raw data entry,
	 * or one of a partition's (up to two) partition data entries.
	 *
	 * Mirrors Dolphin's m_data_entries, which is a map keyed on each
	 * region's *end* offset and looked up with upper_bound(): the region
	 * covering an offset is the first one whose end is past it. Kept
	 * sorted by `end`.
	 */
	struct DataRegion {
		uint64_t end;		// exclusive end offset within the image
		uint32_t index;		// index into m_partitions or m_rawData
		bool is_partition;
	};

	/**
	 * Find the region covering a given byte offset within the
	 * decompressed disc image.
	 * @param offset	[in] Byte offset within the decompressed image.
	 * @return Pointer to the region, or nullptr if the offset is past
	 *         every region.
	 */
	const DataRegion *findRegion(uint64_t offset) const;

	/**
	 * Get a partition's sector geometry.
	 * @param part_idx	[in] Partition index.
	 * @param first_sector	[out] First raw sector of the partition's data.
	 * @param total_sectors	[out] Total raw sectors of partition data,
	 *			spanning both partition data entries.
	 * @return True on success; false if the entries are inconsistent.
	 */
	bool partitionGeometry(uint32_t part_idx,
		uint32_t *first_sector, uint32_t *total_sectors) const;

	/**
	 * Fetch a container chunk (group) into m_chunkCache, decompressing
	 * and, for RVZ, unpacking it if necessary, and parsing any hash-tree
	 * exception lists it carries into m_chunkExceptions. No-op if the
	 * requested group is already cached.
	 * @param group_idx	[in] Group index.
	 * @param expected_size	[in] Expected decompressed size of this
	 *			group's payload. Equal to m_chunkSize (or, for
	 *			partition data, the decrypted chunk size),
	 *			except for the final group of an entry, which
	 *			may be shorter.
	 * @param abs_offset	[in] Byte offset of this group's first byte
	 *			within the address space its junk data is keyed
	 *			on. Only meaningful for RVZ pack-stream junk
	 *			records; ignored otherwise.
	 * @param exception_lists	[in] Number of hash-tree exception lists
	 *			prefixed to this group's data. 0 for raw data.
	 * @return 0 on success; -1 on error (errno set).
	 */
	int fetchGroup(uint32_t group_idx, uint32_t expected_size,
		uint64_t abs_offset, uint32_t exception_lists);

	/**
	 * Read decrypted, hash-stripped partition data, appending the
	 * hash-tree exceptions covering it to m_groupExceptions.
	 *
	 * Mirrors Dolphin's ReadWiiDecrypted() + ReadFromGroups() for the
	 * partition case, including the exception_list_index /
	 * additional_offset pair that rebases each chunk's exceptions onto the
	 * 2 MB group's hash blocks.
	 *
	 * @param part_idx	[in] Partition index.
	 * @param dec_offset	[in] Byte offset within the partition's
	 *			decrypted data.
	 * @param size		[in] Number of bytes to read.
	 * @param out		[out] Output buffer, size bytes.
	 * @return 0 on success; -1 on error (errno set).
	 */
	int readPartitionDecrypted(uint32_t part_idx, uint64_t dec_offset,
		uint32_t size, uint8_t *out);

	/**
	 * Rebuild one 2 MB hash group of a partition into m_groupCache.
	 * No-op if that group is already cached.
	 * @param part_idx	[in] Partition index.
	 * @param group_idx	[in] Hash group index within the partition.
	 * @return 0 on success; -1 on error (errno set).
	 */
	int rebuildPartitionGroup(uint32_t part_idx, uint32_t group_idx);

	/**
	 * Decode an RVZ pack stream (WIACompression.cpp's format: a
	 * sequence of big-endian-uint32_t-prefixed junk/literal records)
	 * into a group-sized output buffer.
	 * @param out		[out] Output buffer, exactly out_size bytes.
	 * @param out_size	[in] Size of out, in bytes.
	 * @param packed	[in] Decompressed pack-stream bytes.
	 * @param packed_size	[in] Size of packed, in bytes.
	 * @param base_offset	[in] Absolute byte offset, within the
	 *			decompressed disc image, of out[0].
	 * @return 0 on success; -1 on error (errno set).
	 */
	int decodePackStream(uint8_t *out, uint32_t out_size,
		const uint8_t *packed, uint32_t packed_size, uint64_t base_offset);

private:
	bool m_isRvz;			// true for RVZ, false for WIA
	uint32_t m_chunkSize;		// container compression unit, bytes

	// The first 0x80 bytes of the decompressed disc image are embedded
	// directly in WiaHeader2_t and are NOT covered by any raw data entry
	// (verified against Dolphin's Read(), WIABlob.cpp:320-331).
	std::array<uint8_t, 0x80> m_discHeader;

	uint32_t m_codec;		// WiaCodec_e
	std::array<uint8_t, 8> m_compressorData;
	uint8_t m_compressorDataSize;
	std::vector<WiaPartitionEntry_t> m_partitions;
	std::vector<WiaRawDataEntry_t> m_rawData;

	// NOTE: Internally normalized to the RVZ variant (WiaRvzGroupEntry_t)
	// regardless of container type: WIA group entries are widened at
	// load time with rvz_packed_size == 0. WiaGroupEntry_t (8 bytes) is
	// not a prefix-compatible subset we can alias, and decodeGroup()
	// needs rvz_packed_size uniformly available, so a single superset
	// vector is simpler and safer than two parallel tables. See the
	// task report for the reasoning; this is a deliberate deviation
	// from the plan's literal member type.
	std::vector<WiaRvzGroupEntry_t> m_groups;

	// All regions of the image, sorted by end offset. See DataRegion.
	std::vector<DataRegion> m_dataRegions;

	std::vector<uint8_t> m_chunkCache;	// one decompressed container chunk
	uint32_t m_chunkCacheIdx;		// group index in cache, ~0U if empty
	// Hash-tree exception lists carried by the cached chunk. Offsets are
	// host byte order and still chunk-relative.
	std::vector<std::vector<WiaHashException> > m_chunkExceptions;
	// Staging buffer for a chunk's decompressed bytes. Needed because a
	// partition chunk's exception-list region precedes its payload and its
	// size isn't known until parsed, and because an RVZ pack stream has to
	// be decoded out of it rather than into place.
	std::vector<uint8_t> m_decompBuf;

	// Partition reconstruction.
	std::unique_ptr<WiaPartitionRebuilder> m_rebuilder;
	uint32_t m_rebuilderPartIdx;		// partition m_rebuilder is keyed to
	uint32_t m_chunkSizeDec;		// chunk size in decrypted bytes
	uint32_t m_excListsPerChunk;		// exception lists per partition chunk
	std::vector<uint8_t> m_groupStripped;	// GROUP_STRIPPED_SIZE staging buffer
	std::vector<WiaHashException> m_groupExceptions;
	std::vector<uint8_t> m_groupCache;	// one rebuilt 2 MB hash group
	// (partition index << 32) | group index of m_groupCache; ~0ULL if empty.
	uint64_t m_groupCacheKey;

	uint64_t m_fileSize;			// underlying file size, in bytes
};
