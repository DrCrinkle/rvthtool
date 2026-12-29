/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaReader.cpp: WIA/RVZ disc image reader class.                         *
 *                                                                         *
 * Portions adapted from Dolphin (GPL-2.0-or-later):                      *
 * Source/Core/DiscIO/WIABlob.cpp, WIACompression.cpp @                   *
 * 66d8a892203d76a1f7349ed07526089b828e3835                               *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "WiaReader.hpp"
#include "WiaDecompressor.hpp"
#include "WiaJunk.hpp"
#include "WiaPartitionRebuilder.hpp"
#include "byteswap.h"

// For LBA_TO_BYTES()
#include "nhcd_structs.h"

// Nettle SHA-1
#include <nettle/sha1.h>

// C includes (C++ namespace)
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>

// C++ includes
#include <algorithm>

namespace {

// Wii sector size (Dolphin's VolumeWii::BLOCK_TOTAL_SIZE = BLOCK_HEADER_SIZE
// (0x400) + BLOCK_DATA_SIZE (0x7C00)). Group boundaries for a raw data
// entry are aligned to *this*, not to chunk_size: WIABlob.cpp's
// ReadFromGroups() rounds data_offset down to a WII_SECTOR_SIZE boundary
// (folding the skipped bytes into data_size) before dividing by chunk_size
// to find group indices. Missing this rounding gives the right group index
// but the wrong group boundaries/expected size whenever an entry's
// data_offset isn't already chunk_size-aligned -- e.g. this corpus's first
// raw data entry starts at byte 128 (right after the embedded disc header),
// which is not a chunk_size-aligned offset.
constexpr uint64_t WIA_SECTOR_SIZE = 32768;

/**
 * Does [base+off, base+off+size) fit within a file of size file_size?
 * Written to avoid integer overflow when off/size come from an untrusted
 * (possibly corrupted) file and may be arbitrarily large 64-bit values.
 * @param base		[in] Base offset (container start within the file).
 * @param off		[in] Container-relative offset.
 * @param size		[in] Size of the range, in bytes.
 * @param file_size	[in] Size of the underlying file, in bytes.
 * @return True if the range fits; false otherwise (including overflow).
 */
bool rangeFitsInFile(uint64_t base, uint64_t off, uint64_t size, uint64_t file_size)
{
	if (off > UINT64_MAX - base) {
		return false;
	}
	const uint64_t abs_off = base + off;
	if (abs_off > file_size) {
		return false;
	}
	return (size <= file_size - abs_off);
}

}  // namespace

/**
 * Is a given disc image supported by the WIA/RVZ reader?
 * @param sbuf	[in] Sector buffer. (first LBA of the disc)
 * @param size	[in] Size of sbuf. (should be 512 or larger)
 * @return True if supported; false if not.
 */
bool WiaReader::isSupported(const uint8_t *sbuf, size_t size)
{
	assert(sbuf != nullptr);
	if (!sbuf || size < sizeof(uint32_t)) {
		return false;
	}

	uint32_t magic;
	memcpy(&magic, sbuf, sizeof(magic));
	magic = be32_to_cpu(magic);
	return (magic == WIA_MAGIC || magic == RVZ_MAGIC);
}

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
WiaReader::WiaReader(const RefFilePtr &file, uint32_t lba_start, uint32_t lba_len)
	: super(file, lba_start, lba_len)
	, m_isRvz(false)
	, m_chunkSize(0)
	, m_discHeader()
	, m_codec(WIA_CODEC_NONE)
	, m_compressorData()
	, m_compressorDataSize(0)
	, m_chunkCacheIdx(~0U)
	, m_rebuilderPartIdx(~0U)
	, m_chunkSizeDec(0)
	, m_excListsPerChunk(0)
	, m_groupCacheKey(~0ULL)
	, m_fileSize(0)
{
	int err = 0;
	WiaHeader1_t h1;
	WiaHeader2_t h2;

	if (!isOpen()) {
		// File wasn't opened.
		return;
	}

	// Get the file size. Needed to validate every offset the container
	// claims, since a corrupted/hostile file must never cause an
	// out-of-bounds seek or an absurd allocation.
	{
		const off64_t fsize = m_file->size();
		if (fsize < 0) {
			err = errno;
			if (err == 0) {
				err = EIO;
			}
			goto fail;
		}
		m_fileSize = static_cast<uint64_t>(fsize);
	}

	// Step 1: Read header 1.
	{
		int ret = m_file->seeko(LBA_TO_BYTES(lba_start), SEEK_SET);
		if (ret != 0) {
			err = errno;
			if (err == 0) {
				err = EIO;
			}
			goto fail;
		}
		size_t size = m_file->read(&h1, 1, sizeof(h1));
		if (size != sizeof(h1)) {
			err = errno;
			if (err == 0) {
				err = EIO;
			}
			goto fail;
		}
	}

	// Step 2: Check magic; set m_isRvz.
	{
		const uint32_t magic = be32_to_cpu(h1.magic);
		if (magic == WIA_MAGIC) {
			m_isRvz = false;
		} else if (magic == RVZ_MAGIC) {
			m_isRvz = true;
		} else {
			err = EINVAL;
			goto fail;
		}
	}

	// Step 3: Verify header_2_size.
	if (be32_to_cpu(h1.header_2_size) != sizeof(WiaHeader2_t)) {
		err = EIO;
		goto fail;
	}

	// Step 4: Read header 2 and verify its SHA-1.
	{
		size_t size = m_file->read(&h2, 1, sizeof(h2));
		if (size != sizeof(h2)) {
			err = errno;
			if (err == 0) {
				err = EIO;
			}
			goto fail;
		}

		struct sha1_ctx sha1;
		std::array<uint8_t, SHA1_DIGEST_SIZE> digest;
		sha1_init(&sha1);
		sha1_update(&sha1, sizeof(h2), reinterpret_cast<const uint8_t*>(&h2));
		sha1_digest(&sha1, digest.data());
		static_assert(sizeof(h1.header_2_hash) == SHA1_DIGEST_SIZE, "header_2_hash size mismatch");
		if (memcmp(digest.data(), h1.header_2_hash, sizeof(h1.header_2_hash)) != 0) {
			err = EIO;
			goto fail;
		}
	}

	// Step 5: Codec, chunk size, compressor data, embedded disc header.
	m_codec = be32_to_cpu(h2.compression_type);
	m_chunkSize = be32_to_cpu(h2.chunk_size);
	static_assert(sizeof(h2.disc_header) == 0x80, "disc_header size mismatch");
	memcpy(m_discHeader.data(), h2.disc_header, sizeof(h2.disc_header));
	if (h2.compressor_data_size > sizeof(h2.compressor_data)) {
		// Claims more setup bytes than the header actually has room for.
		err = EIO;
		goto fail;
	}
	m_compressorDataSize = h2.compressor_data_size;
	memcpy(m_compressorData.data(), h2.compressor_data, sizeof(h2.compressor_data));

	if (!WiaDecompressor::isAvailable(m_codec)) {
		// Unsupported codec: unknown, not compiled in, or (PURGE)
		// deliberately unsupported -- dolphin-tool cannot produce a
		// PURGE-codec file, so a decoder for it could never be
		// validated against real or generatable test material. See
		// WiaDecompressor.hpp.
		err = ENOTSUP;
		goto fail;
	}

	// Reject codec/container combinations that cannot exist, beyond what
	// isAvailable() already catches (which handles PURGE unconditionally,
	// for every container). ZSTD postdates WIA and only RVZ ever selects
	// it; accepting it in a WIA file would mean this code is misparsing
	// something, not that the file is merely unusual. (Verified against
	// Dolphin's Initialize(), WIABlob.cpp:158-160:
	// `m_compression_type > (RVZ ? Zstd : LZMA2) ||
	// (RVZ && m_compression_type == Purge)` is its rejection test --
	// the second half is redundant with isAvailable() here.)
	if (!m_isRvz && m_codec == WIA_CODEC_ZSTD) {
		err = EIO;
		goto fail;
	}

	// Step 6: Validate chunk size.
	if (m_chunkSize == 0 || (m_chunkSize % 32768) != 0) {
		err = EIO;
		goto fail;
	}
	if (!m_isRvz && (m_chunkSize % (2U*1024U*1024U)) != 0) {
		// WIA (unlike RVZ) additionally requires a 2 MB-aligned chunk size.
		err = EIO;
		goto fail;
	}

	// Step 7: Read the entry tables.

	// -- Partition entries --
	{
		const uint32_t count = be32_to_cpu(h2.number_of_partition_entries);
		const uint32_t entry_size = be32_to_cpu(h2.partition_entry_size);
		if (count > 0 && entry_size != sizeof(WiaPartitionEntry_t)) {
			err = EIO;
			goto fail;
		}
		const uint64_t offset = be64_to_cpu(h2.partition_entries_offset);
		const uint64_t total_size = static_cast<uint64_t>(count) * sizeof(WiaPartitionEntry_t);
		if (!rangeFitsInFile(static_cast<uint64_t>(LBA_TO_BYTES(lba_start)), offset, total_size, m_fileSize)) {
			err = EIO;
			goto fail;
		}

		m_partitions.resize(count);
		if (count > 0) {
			int ret = m_file->seeko(containerOffset(offset), SEEK_SET);
			if (ret != 0) {
				err = errno;
				if (err == 0) err = EIO;
				goto fail;
			}
			size_t got = m_file->read(m_partitions.data(), 1, total_size);
			if (got != total_size) {
				err = errno;
				if (err == 0) err = EIO;
				goto fail;
			}
		}

		// Header 2's only table hash.
		struct sha1_ctx sha1;
		std::array<uint8_t, SHA1_DIGEST_SIZE> digest;
		sha1_init(&sha1);
		sha1_update(&sha1, static_cast<size_t>(total_size),
			reinterpret_cast<const uint8_t*>(m_partitions.data()));
		sha1_digest(&sha1, digest.data());
		static_assert(sizeof(h2.partition_entries_hash) == SHA1_DIGEST_SIZE, "partition_entries_hash size mismatch");
		if (memcmp(digest.data(), h2.partition_entries_hash, sizeof(h2.partition_entries_hash)) != 0) {
			err = EIO;
			goto fail;
		}
	}

	// -- Raw data entries --
	//
	// CORRECTION (verified against Dolphin WIABlob.cpp:211-216 @ 66d8a89):
	// unlike the partition entry table, the raw-data and group entry tables
	// are stored COMPRESSED with the container's codec. raw_data_entries_size
	// / group_entries_size are the ON-DISK (compressed) byte counts, not
	// count*sizeof(entry) -- an earlier reading of the plan assumed the
	// latter, which a real file disproves (this corpus file has 5 raw data
	// entries, sizeof(WiaRawDataEntry_t)==24, but raw_data_entries_size==68).
	// Dolphin decompresses both tables with the main container codec
	// (ReadCompressedData(), called with m_compression_type) before parsing.
	{
		const uint32_t count = be32_to_cpu(h2.number_of_raw_data_entries);
		const uint64_t decompressed_size = static_cast<uint64_t>(count) * sizeof(WiaRawDataEntry_t);
		const uint64_t on_disk_size = be32_to_cpu(h2.raw_data_entries_size);
		const uint64_t offset = be64_to_cpu(h2.raw_data_entries_offset);
		if (!rangeFitsInFile(static_cast<uint64_t>(LBA_TO_BYTES(lba_start)), offset, on_disk_size, m_fileSize)) {
			err = EIO;
			goto fail;
		}

		m_rawData.resize(count);
		if (count > 0) {
			std::vector<uint8_t> compressed(on_disk_size);
			int ret = m_file->seeko(containerOffset(offset), SEEK_SET);
			if (ret != 0) {
				err = errno;
				if (err == 0) err = EIO;
				goto fail;
			}
			size_t got = m_file->read(compressed.data(), 1, on_disk_size);
			if (got != on_disk_size) {
				err = errno;
				if (err == 0) err = EIO;
				goto fail;
			}
			const size_t n = WiaDecompressor::decompress(m_codec,
				compressed.data(), on_disk_size,
				reinterpret_cast<uint8_t*>(m_rawData.data()), decompressed_size,
				m_compressorData.data(), m_compressorDataSize);
			if (n != decompressed_size) {
				err = EIO;
				goto fail;
			}
		}

		// Structural validation: each entry's region must fit within
		// the decompressed image, with no overflow.
		const uint64_t iso_size = be64_to_cpu(h1.iso_file_size);
		for (const auto &e : m_rawData) {
			const uint64_t d_off = be64_to_cpu(e.data_offset);
			const uint64_t d_size = be64_to_cpu(e.data_size);
			if (d_size > iso_size || d_off > iso_size - d_size) {
				err = EIO;
				goto fail;
			}
		}
	}

	// -- Group entries -- (also compressed; see the note above.)
	{
		const uint32_t count = be32_to_cpu(h2.number_of_group_entries);
		const size_t on_disk_entry_size = m_isRvz ? sizeof(WiaRvzGroupEntry_t) : sizeof(WiaGroupEntry_t);
		const uint64_t decompressed_size = static_cast<uint64_t>(count) * on_disk_entry_size;
		const uint64_t on_disk_size = be32_to_cpu(h2.group_entries_size);
		const uint64_t offset = be64_to_cpu(h2.group_entries_offset);
		if (!rangeFitsInFile(static_cast<uint64_t>(LBA_TO_BYTES(lba_start)), offset, on_disk_size, m_fileSize)) {
			err = EIO;
			goto fail;
		}

		m_groups.resize(count);
		if (count > 0) {
			std::vector<uint8_t> compressed(on_disk_size);
			int ret = m_file->seeko(containerOffset(offset), SEEK_SET);
			if (ret != 0) {
				err = errno;
				if (err == 0) err = EIO;
				goto fail;
			}
			size_t got = m_file->read(compressed.data(), 1, on_disk_size);
			if (got != on_disk_size) {
				err = errno;
				if (err == 0) err = EIO;
				goto fail;
			}

			if (m_isRvz) {
				const size_t n = WiaDecompressor::decompress(m_codec,
					compressed.data(), on_disk_size,
					reinterpret_cast<uint8_t*>(m_groups.data()), decompressed_size,
					m_compressorData.data(), m_compressorDataSize);
				if (n != decompressed_size) {
					err = EIO;
					goto fail;
				}
			} else {
				// WIA group entries are narrower (no rvz_packed_size).
				// Decompress into a temporary on-disk-shaped array, then
				// widen into the unified internal representation.
				std::vector<WiaGroupEntry_t> onDisk(count);
				const size_t n = WiaDecompressor::decompress(m_codec,
					compressed.data(), on_disk_size,
					reinterpret_cast<uint8_t*>(onDisk.data()), decompressed_size,
					m_compressorData.data(), m_compressorDataSize);
				if (n != decompressed_size) {
					err = EIO;
					goto fail;
				}
				for (uint32_t i = 0; i < count; i++) {
					m_groups[i].data_offset = onDisk[i].data_offset;
					m_groups[i].data_size = onDisk[i].data_size;
					m_groups[i].rvz_packed_size = 0;
				}
			}
		}

		// Structural validation: raw data entries' group ranges must
		// be internally consistent and fall within the group table.
		for (const auto &e : m_rawData) {
			const uint64_t g_idx = be32_to_cpu(e.group_index);
			const uint64_t g_count = be32_to_cpu(e.number_of_groups);
			if (g_idx > m_groups.size() || g_count > m_groups.size() - g_idx) {
				err = EIO;
				goto fail;
			}
			// Group boundaries are aligned to WIA_SECTOR_SIZE, not to
			// entry.data_offset itself; round down and grow data_size
			// to match before computing the expected group count.
			const uint64_t d_off = be64_to_cpu(e.data_offset);
			const uint64_t d_size = be64_to_cpu(e.data_size);
			const uint64_t skipped = d_off % WIA_SECTOR_SIZE;
			const uint64_t adj_size = d_size + skipped;
			const uint64_t expected_groups = (adj_size + m_chunkSize - 1) / m_chunkSize;
			if (g_count != expected_groups) {
				err = EIO;
				goto fail;
			}
		}
	}

	// Step 7b: Validate the partition entries and build the region table.
	//
	// Partition data entries address the disc in *sectors*, and their
	// group counts are expressed in terms of the container chunk size, so
	// the same structural checks the raw data entries get have to be
	// redone in sector terms here.
	{
		const uint64_t iso_size = be64_to_cpu(h1.iso_file_size);
		const uint32_t chunk_sectors = m_chunkSize / WiaPartitionRebuilder::BLOCK_TOTAL_SIZE;

		for (const auto &part : m_partitions) {
			const uint32_t fs0 = be32_to_cpu(part.data_entries[0].first_sector);
			for (const auto &pde : part.data_entries) {
				const uint32_t nsec = be32_to_cpu(pde.number_of_sectors);
				if (nsec == 0) {
					// Empty region; Dolphin ignores these entirely.
					continue;
				}
				const uint32_t fs = be32_to_cpu(pde.first_sector);
				if (fs < fs0) {
					err = EIO;
					goto fail;
				}
				// The region must lie within the decompressed image.
				const uint64_t end = (static_cast<uint64_t>(fs) + nsec) *
					WiaPartitionRebuilder::BLOCK_TOTAL_SIZE;
				if (end > iso_size) {
					err = EIO;
					goto fail;
				}
				// A data entry must begin on a 2 MB hash group
				// boundary relative to the partition's start.
				//
				// This is not a gratuitous restriction: Dolphin
				// derives both a chunk's exception `additional_offset`
				// and its junk-data offset from the chunk's position
				// within its *data entry*, while the writer derives
				// them from the position within the *partition*. Those
				// two agree only because a data entry starts a whole
				// number of hash groups into the partition (its writer
				// aligns the split point to GROUP_TOTAL_SIZE). If that
				// ever didn't hold, both values would be wrong and the
				// reconstruction would be silently corrupt, so refuse
				// the file instead.
				if ((fs - fs0) % WiaPartitionRebuilder::BLOCKS_PER_GROUP != 0) {
					err = EIO;
					goto fail;
				}
				// Group range must be internally consistent.
				const uint64_t g_idx = be32_to_cpu(pde.group_index);
				const uint64_t g_count = be32_to_cpu(pde.number_of_groups);
				if (g_idx > m_groups.size() || g_count > m_groups.size() - g_idx) {
					err = EIO;
					goto fail;
				}
				const uint64_t expected_groups =
					(static_cast<uint64_t>(nsec) + chunk_sectors - 1) / chunk_sectors;
				if (g_count != expected_groups) {
					err = EIO;
					goto fail;
				}
			}
		}

		// Region table: one entry per non-empty raw data entry and per
		// non-empty partition data entry, keyed on the region's end
		// offset. (Dolphin: m_data_entries.)
		m_dataRegions.reserve(m_rawData.size() + (m_partitions.size() * 2));
		for (size_t i = 0; i < m_partitions.size(); i++) {
			for (const auto &pde : m_partitions[i].data_entries) {
				const uint32_t nsec = be32_to_cpu(pde.number_of_sectors);
				if (nsec == 0) {
					continue;
				}
				const uint64_t end =
					(static_cast<uint64_t>(be32_to_cpu(pde.first_sector)) + nsec) *
					WiaPartitionRebuilder::BLOCK_TOTAL_SIZE;
				m_dataRegions.push_back({end, static_cast<uint32_t>(i), true});
			}
		}
		for (size_t i = 0; i < m_rawData.size(); i++) {
			const uint64_t d_size = be64_to_cpu(m_rawData[i].data_size);
			if (d_size == 0) {
				continue;
			}
			const uint64_t end = be64_to_cpu(m_rawData[i].data_offset) + d_size;
			m_dataRegions.push_back({end, static_cast<uint32_t>(i), false});
		}
		std::sort(m_dataRegions.begin(), m_dataRegions.end(),
			[](const DataRegion &a, const DataRegion &b) {
				return a.end < b.end;
			});
	}

	// Step 8: Set m_lba_len from the container header, unconditionally.
	//
	// The constructor's lba_len argument cannot be trusted as the image
	// length: RvtHPrivate::openGcm() calls Reader::open() with lba_len
	// derived from the *compressed* file size on disk (BYTES_TO_LBA(len)),
	// which is meaningless for WIA/RVZ -- the whole point of the format is
	// that the on-disk size is smaller than the decompressed image. An
	// earlier version of this code only fell back to the header when
	// lba_len == 0, which meant every caller going through openGcm() (i.e.
	// every real-world open of a standalone .wia/.rvz) silently truncated
	// the image to the size of the compressed file. CisoReader has the
	// same class of problem and gets it right (CisoReader.cpp:133,186):
	// it stores the caller's value separately as m_real_lba_len (the
	// physical file extent) and always computes m_lba_len from the
	// container's own metadata. Follow that precedent here.
	{
		const uint64_t iso_file_size = be64_to_cpu(h1.iso_file_size);
		if (iso_file_size == 0 || iso_file_size / LBA_SIZE > UINT32_MAX) {
			// Zero-length image, or one that would overflow the
			// uint32_t LBA count -- reject rather than silently
			// truncating or wrapping.
			err = EIO;
			goto fail;
		}
		m_lba_len = static_cast<uint32_t>(iso_file_size / LBA_SIZE);
	}

	// Step 9.
	m_type = RVTH_ImageType_GCM;

	// Step 10: Raw-only readers allocate chunk buffers on first use.
	// Explicit zero groups need neither a cache nor a decompression buffer.

	// Partition data is stored decrypted and hash-stripped, so a container
	// chunk of m_chunkSize raw bytes holds only 0x7C00 of every 0x8000.
	// (Dolphin: ReadWiiDecrypted()'s chunk_size.)
	m_chunkSizeDec = (m_chunkSize / WiaPartitionRebuilder::BLOCK_TOTAL_SIZE) *
		WiaPartitionRebuilder::BLOCK_DATA_SIZE;
	// One exception list per 2 MB hash group a chunk covers, at minimum one.
	m_excListsPerChunk = std::max<uint32_t>(1U,
		static_cast<uint32_t>(m_chunkSizeDec / WiaPartitionRebuilder::GROUP_STRIPPED_SIZE));

	if (!m_partitions.empty()) {
		m_chunkCache.resize(m_chunkSize);
		m_groupStripped.resize(WiaPartitionRebuilder::GROUP_STRIPPED_SIZE);
		m_groupCache.resize(WiaPartitionRebuilder::GROUP_RAW_SIZE);
		// Reserve room for the payload plus the largest exception-list region.
		m_decompBuf.resize(m_chunkSize +
			WiaPartitionRebuilder::MAX_SIZE_PER_EXCEPTION_LIST * m_excListsPerChunk);
	}

	// Reader initialized.
	return;

fail:
	// Failed to initialize the reader.
	m_file.reset();
	errno = err;
}

/**
 * Get the absolute file offset for a container-relative offset.
 * @param off	[in] Container-relative byte offset.
 * @return Absolute file offset.
 */
off64_t WiaReader::containerOffset(uint64_t off) const
{
	return LBA_TO_BYTES(m_lba_start) + static_cast<off64_t>(off);
}

/**
 * Find the region covering a given byte offset within the decompressed
 * disc image.
 * @param offset	[in] Byte offset within the decompressed image.
 * @return Pointer to the region, or nullptr if past every region.
 */
const WiaReader::DataRegion *WiaReader::findRegion(uint64_t offset) const
{
	// The first region whose end is past the offset. Regions are
	// contiguous and non-overlapping in every valid file, so this is the
	// region containing it; the caller still verifies containment.
	const auto it = std::upper_bound(m_dataRegions.begin(), m_dataRegions.end(), offset,
		[](uint64_t off, const DataRegion &r) {
			return off < r.end;
		});
	return (it != m_dataRegions.end()) ? &(*it) : nullptr;
}

/**
 * Get a partition's sector geometry.
 * @param part_idx	[in] Partition index.
 * @param first_sector	[out] First raw sector of the partition's data.
 * @param total_sectors	[out] Total raw sectors, spanning both data entries.
 * @return True on success; false if the entries are inconsistent.
 */
bool WiaReader::partitionGeometry(uint32_t part_idx,
	uint32_t *first_sector, uint32_t *total_sectors) const
{
	if (part_idx >= m_partitions.size()) {
		return false;
	}
	const WiaPartitionEntry_t &part = m_partitions[part_idx];
	const uint32_t fs0 = be32_to_cpu(part.data_entries[0].first_sector);

	// A partition's decrypted data spans both of its data entries, so the
	// total is measured to the end of the second one when it exists.
	// (Dolphin: Read()'s partition_total_sectors.)
	uint32_t total;
	const uint32_t nsec1 = be32_to_cpu(part.data_entries[1].number_of_sectors);
	if (nsec1 != 0) {
		const uint32_t fs1 = be32_to_cpu(part.data_entries[1].first_sector);
		if (fs1 < fs0) {
			return false;
		}
		total = fs1 - fs0 + nsec1;
		if (total < nsec1) {
			// uint32_t overflow.
			return false;
		}
	} else {
		total = be32_to_cpu(part.data_entries[0].number_of_sectors);
	}
	if (total == 0) {
		return false;
	}

	*first_sector = fs0;
	*total_sectors = total;
	return true;
}

/**
 * Decode an RVZ pack stream into a group-sized output buffer.
 * @param out		[out] Output buffer, exactly out_size bytes.
 * @param out_size	[in] Size of out, in bytes.
 * @param packed	[in] Decompressed pack-stream bytes.
 * @param packed_size	[in] Size of packed, in bytes.
 * @param base_offset	[in] Absolute byte offset, within the decompressed
 *			disc image, of out[0].
 * @return 0 on success; -1 on error (errno set).
 */
int WiaReader::decodePackStream(uint8_t *out, uint32_t out_size,
	const uint8_t *packed, uint32_t packed_size, uint64_t base_offset)
{
	uint32_t out_pos = 0;
	uint32_t in_pos = 0;

	while (out_pos < out_size) {
		if (static_cast<uint64_t>(in_pos) + sizeof(uint32_t) > packed_size) {
			// Truncated stream: not even a full size field left.
			errno = EIO;
			return -1;
		}
		uint32_t rec;
		memcpy(&rec, packed + in_pos, sizeof(rec));
		rec = be32_to_cpu(rec);
		in_pos += sizeof(rec);

		const bool is_junk = (rec & 0x80000000U) != 0;
		const uint32_t rec_size = rec & 0x7FFFFFFFU;

		if (rec_size > out_size - out_pos) {
			// This record would overrun the destination group buffer.
			errno = EIO;
			return -1;
		}

		if (is_junk) {
			if (static_cast<uint64_t>(in_pos) + WiaJunk::SEED_SIZE > packed_size) {
				errno = EIO;
				return -1;
			}
			WiaJunk::generate(out + out_pos, rec_size, packed + in_pos, base_offset + out_pos);
			in_pos += static_cast<uint32_t>(WiaJunk::SEED_SIZE);
		} else {
			if (static_cast<uint64_t>(in_pos) + rec_size > packed_size) {
				// Literal record runs past the end of the stream.
				errno = EIO;
				return -1;
			}
			memcpy(out + out_pos, packed + in_pos, rec_size);
			in_pos += rec_size;
		}
		out_pos += rec_size;
	}

	return 0;
}

/**
 * Fetch a container chunk (group) into m_chunkCache.
 * @param group_idx		[in] Group index.
 * @param expected_size		[in] Expected decompressed payload size.
 * @param abs_offset		[in] Offset of this group within the address
 *				space its junk data is keyed on.
 * @param exception_lists	[in] Number of hash-tree exception lists.
 * @return 0 on success; -1 on error (errno set).
 */
int WiaReader::fetchGroup(uint32_t group_idx, uint32_t expected_size,
	uint64_t abs_offset, uint32_t exception_lists)
{
	if (m_chunkCacheIdx == group_idx) {
		// Already cached, exception lists included.
		return 0;
	}

	// Invalidate up front: every early return below leaves the cache
	// contents undefined, and a stale index would serve them as valid.
	m_chunkCacheIdx = ~0U;
	m_chunkExceptions.clear();
	m_chunkExceptions.resize(exception_lists);

	if (group_idx >= m_groups.size() || expected_size > m_chunkSize) {
		// Should have been caught by table validation at construction time.
		errno = EIO;
		return -1;
	}

	const WiaRvzGroupEntry_t &group = m_groups[group_idx];
	uint32_t on_disk_size = be32_to_cpu(group.data_size);
	uint32_t codec = m_codec;

	if (m_isRvz) {
		if (!(on_disk_size & 0x80000000U)) {
			// This group is stored uncompressed, regardless of the
			// container's codec.
			codec = WIA_CODEC_NONE;
		}
		on_disk_size &= 0x7FFFFFFFU;
	}

	if (m_chunkCache.empty()) {
		m_chunkCache.resize(m_chunkSize);
	}
	if (on_disk_size == 0) {
		// The group is entirely zero bytes; don't touch the file.
		// It carries no exception lists either: Dolphin's
		// ReadFromGroups() short-circuits to memset() before the code
		// that would collect them.
		memset(m_chunkCache.data(), 0, expected_size);
		m_chunkCacheIdx = group_idx;
		return 0;
	}

	if (on_disk_size > m_fileSize) {
		// Cannot possibly be correct; refuse rather than attempt a
		// huge allocation/read for a corrupted group entry.
		errno = EIO;
		return -1;
	}

	const uint32_t packed_size = m_isRvz ? be32_to_cpu(group.rvz_packed_size) : 0;
	// A stored raw group already has the cache layout. Read it in full even
	// for a one-sector request, so a truncated tail still fails the fill.
	const bool stored_raw = exception_lists == 0 && codec == WIA_CODEC_NONE &&
		packed_size == 0 && on_disk_size == expected_size;
	const off64_t file_off = containerOffset(
		static_cast<uint64_t>(be32_to_cpu(group.data_offset)) << 2);
	std::vector<uint8_t> compressed(stored_raw ? 0 : on_disk_size);
	{
		int ret = m_file->seeko(file_off, SEEK_SET);
		if (ret != 0) {
			if (errno == 0) errno = EIO;
			return -1;
		}
		uint8_t *const dest = stored_raw ? m_chunkCache.data() : compressed.data();
		size_t got = m_file->read(dest, 1, on_disk_size);
		if (got != on_disk_size) {
			if (errno == 0) errno = EIO;
			return -1;
		}
	}
	if (stored_raw) {
		m_chunkCacheIdx = group_idx;
		return 0;
	}

	if (packed_size > m_fileSize) {
		errno = EIO;
		return -1;
	}
	// Bytes the codec must produce after the exception-list region: an RVZ
	// pack stream, or the chunk's plain payload.
	const uint32_t stream_size = (packed_size != 0) ? packed_size : expected_size;

	// The exception lists come first, and the RVZ pack stream begins only
	// after all of them -- Dolphin gates its pack decompressor on
	// `m_rvz_packed_size != 0 && m_exception_lists == 0`
	// (Chunk::Decompress()), so rvz_packed_size counts pack-stream bytes
	// only. Where the lists live depends on the codec: for NONE they sit
	// uncompressed at the front of the on-disk bytes (padded so the region
	// ends 4-byte aligned); for the real stream codecs they are the first
	// bytes of the decompressed output. (PURGE would have belonged in the
	// uncompressed group too, but WiaReader rejects it at construction, so
	// codec can never be WIA_CODEC_PURGE here.)
	const bool compressed_lists = (codec != WIA_CODEC_NONE);
	const uint8_t *cin = compressed.data();
	size_t cin_size = on_disk_size;
	size_t exc_region = 0;

	if (exception_lists > 0 && !compressed_lists) {
		size_t region = 0;
		if (!WiaPartitionRebuilder::parseExceptionLists(cin, cin_size,
			exception_lists, true, &m_chunkExceptions, &region))
		{
			return -1;
		}
		cin += region;
		cin_size -= region;
		// Stripped from the codec's input, so not part of its output.
	}

	{
		const size_t exc_alloc = (exception_lists > 0 && compressed_lists)
			? WiaPartitionRebuilder::MAX_SIZE_PER_EXCEPTION_LIST * exception_lists
			: 0;
		const size_t need = exc_alloc + stream_size;
		if (m_decompBuf.size() < need) {
			m_decompBuf.resize(need);
		}

		const size_t n = WiaDecompressor::decompress(codec,
			cin, cin_size, m_decompBuf.data(), need,
			m_compressorData.data(), m_compressorDataSize);
		if (n == 0) {
			// decompress() sets errno on failure.
			if (errno == 0) errno = EIO;
			return -1;
		}

		if (exception_lists > 0 && compressed_lists) {
			if (!WiaPartitionRebuilder::parseExceptionLists(m_decompBuf.data(), n,
				exception_lists, false, &m_chunkExceptions, &exc_region))
			{
				return -1;
			}
		}

		if (n != exc_region + stream_size) {
			// decompress() reports the actual byte count; a short
			// but "successful" decompress is silent corruption if
			// left unchecked, since zstd/bzip2 don't treat it as
			// an error at that layer. Now that the exception-list
			// region's real size is known, the total is exact.
			errno = EIO;
			return -1;
		}
	}

	{
		const uint8_t *const stream = m_decompBuf.data() + exc_region;
		if (packed_size != 0) {
			if (decodePackStream(m_chunkCache.data(), expected_size,
				stream, packed_size, abs_offset) != 0)
			{
				return -1;
			}
		} else {
			memcpy(m_chunkCache.data(), stream, expected_size);
		}
	}

	m_chunkCacheIdx = group_idx;
	return 0;
}

/**
 * Read decrypted, hash-stripped partition data, appending the hash-tree
 * exceptions covering it to m_groupExceptions.
 * @param part_idx	[in] Partition index.
 * @param dec_offset	[in] Byte offset within the partition's decrypted data.
 * @param size		[in] Number of bytes to read.
 * @param out		[out] Output buffer, size bytes.
 * @return 0 on success; -1 on error (errno set).
 */
int WiaReader::readPartitionDecrypted(uint32_t part_idx, uint64_t dec_offset,
	uint32_t size, uint8_t *out)
{
	if (part_idx >= m_partitions.size() || m_chunkSizeDec == 0) {
		errno = EIO;
		return -1;
	}
	const WiaPartitionEntry_t &part = m_partitions[part_idx];
	const uint32_t fs0 = be32_to_cpu(part.data_entries[0].first_sector);

	for (const auto &pde : part.data_entries) {
		if (size == 0) {
			break;
		}
		const uint32_t nsec = be32_to_cpu(pde.number_of_sectors);
		if (nsec == 0) {
			continue;
		}
		// Offsets here are in the partition's *decrypted* address space,
		// where a sector contributes 0x7C00 bytes rather than 0x8000.
		const uint64_t d_off = static_cast<uint64_t>(be32_to_cpu(pde.first_sector) - fs0) *
			WiaPartitionRebuilder::BLOCK_DATA_SIZE;
		const uint64_t d_size = static_cast<uint64_t>(nsec) *
			WiaPartitionRebuilder::BLOCK_DATA_SIZE;
		if (d_off + d_size <= dec_offset) {
			// Entirely before the requested range.
			continue;
		}
		if (dec_offset < d_off) {
			// A gap between the two data entries; no valid file has
			// one (they are split at a group boundary), and serving
			// zeroes for it would be a guess.
			errno = EIO;
			return -1;
		}

		const uint32_t g_base = be32_to_cpu(pde.group_index);
		const uint32_t g_count = be32_to_cpu(pde.number_of_groups);

		for (uint64_t i = (dec_offset - d_off) / m_chunkSizeDec;
		     i < g_count && size > 0; i++)
		{
			// NOTE: The junk offset passed to fetchGroup() is the
			// chunk's offset within its *data entry*, not within the
			// partition or the image. That is what Dolphin's
			// ReadFromGroups() passes (group_offset_in_data), and it
			// agrees with the writer's partition-relative value only
			// because a data entry begins a whole number of 2 MB hash
			// groups into the partition and 0x1F0000 is an exact
			// multiple of the 0x8000 junk period. The constructor
			// rejects files where that doesn't hold.
			const uint64_t goff_in_data = i * m_chunkSizeDec;
			const uint64_t off_in_chunk = dec_offset - d_off - goff_in_data;
			const uint32_t cur_chunk = static_cast<uint32_t>(
				std::min<uint64_t>(m_chunkSizeDec, d_size - goff_in_data));
			if (off_in_chunk >= cur_chunk) {
				errno = EIO;
				return -1;
			}
			const uint32_t n = static_cast<uint32_t>(
				std::min<uint64_t>(cur_chunk - off_in_chunk, size));

			if (fetchGroup(g_base + static_cast<uint32_t>(i), cur_chunk,
				goff_in_data, m_excListsPerChunk) != 0)
			{
				return -1;
			}
			memcpy(out, m_chunkCache.data() + off_in_chunk, n);

			// Collect this chunk's exceptions. Which of the chunk's
			// lists applies, and where its hashes land among the 2 MB
			// group's 64 hash blocks, both follow from the chunk's
			// position: Dolphin's exception_list_index /
			// additional_offset pair in ReadFromGroups().
			const size_t list_idx = static_cast<size_t>(
				off_in_chunk / WiaPartitionRebuilder::GROUP_STRIPPED_SIZE);
			if (list_idx >= m_chunkExceptions.size()) {
				errno = EIO;
				return -1;
			}
			const uint32_t add_off = static_cast<uint32_t>(
				(goff_in_data % WiaPartitionRebuilder::GROUP_STRIPPED_SIZE) /
				WiaPartitionRebuilder::BLOCK_DATA_SIZE *
				WiaPartitionRebuilder::BLOCK_HEADER_SIZE);
			for (const WiaHashException &src : m_chunkExceptions[list_idx]) {
				const uint32_t abs_off = static_cast<uint32_t>(src.offset) + add_off;
				if (abs_off + RVL_SHA1_DIGEST_SIZE >
				    WiaPartitionRebuilder::GROUP_HEADER_SIZE)
				{
					// Would land outside the group's hash blocks.
					errno = EIO;
					return -1;
				}
				WiaHashException ex = src;
				ex.offset = static_cast<uint16_t>(abs_off);
				m_groupExceptions.push_back(ex);
			}

			dec_offset += n;
			size -= n;
			out += n;
		}
	}

	if (size != 0) {
		// The requested range extends past the partition's data entries.
		errno = EIO;
		return -1;
	}
	return 0;
}

/**
 * Rebuild one 2 MB hash group of a partition into m_groupCache.
 * @param part_idx	[in] Partition index.
 * @param group_idx	[in] Hash group index within the partition.
 * @return 0 on success; -1 on error (errno set).
 */
int WiaReader::rebuildPartitionGroup(uint32_t part_idx, uint32_t group_idx)
{
	const uint64_t key = (static_cast<uint64_t>(part_idx) << 32) | group_idx;
	if (m_groupCacheKey == key) {
		// Already rebuilt.
		return 0;
	}
	// Invalidate: the buffer is about to be overwritten.
	m_groupCacheKey = ~0ULL;

	uint32_t first_sector, total_sectors;
	if (!partitionGeometry(part_idx, &first_sector, &total_sectors)) {
		errno = EIO;
		return -1;
	}

	// Sectors past the end of the partition's data are zero-filled rather
	// than read, and are still hashed and encrypted -- that is what makes
	// the last (partial) group of a partition come out byte-exact.
	// (Dolphin: EncryptGroup()'s `unencrypted_data[block].fill(0)` branch.)
	const uint64_t first_block = static_cast<uint64_t>(group_idx) *
		WiaPartitionRebuilder::BLOCKS_PER_GROUP;
	uint32_t nblocks = 0;
	if (first_block < total_sectors) {
		nblocks = static_cast<uint32_t>(std::min<uint64_t>(
			WiaPartitionRebuilder::BLOCKS_PER_GROUP, total_sectors - first_block));
	}
	const uint32_t avail = nblocks * WiaPartitionRebuilder::BLOCK_DATA_SIZE;
	memset(m_groupStripped.data() + avail, 0,
		WiaPartitionRebuilder::GROUP_STRIPPED_SIZE - avail);

	m_groupExceptions.clear();
	if (avail > 0) {
		if (readPartitionDecrypted(part_idx,
			first_block * WiaPartitionRebuilder::BLOCK_DATA_SIZE,
			avail, m_groupStripped.data()) != 0)
		{
			return -1;
		}
	}

	if (!m_rebuilder || m_rebuilderPartIdx != part_idx) {
		m_rebuilder.reset();
		m_rebuilderPartIdx = ~0U;
		std::unique_ptr<WiaPartitionRebuilder> rebuilder(
			new WiaPartitionRebuilder(m_partitions[part_idx].partition_key));
		if (!rebuilder->isOpen()) {
			if (errno == 0) errno = EIO;
			return -1;
		}
		m_rebuilder = std::move(rebuilder);
		m_rebuilderPartIdx = part_idx;
	}

	if (!m_rebuilder->rebuild(m_groupCache.data(), m_groupStripped.data(),
		m_groupExceptions.empty() ? nullptr : m_groupExceptions.data(),
		m_groupExceptions.size()))
	{
		return -1;
	}

	m_groupCacheKey = key;
	return 0;
}

/**
 * Read data from the disc image.
 * @param ptr		[out] Read buffer.
 * @param lba_start	[in] Starting LBA.
 * @param lba_len	[in] Length, in LBAs.
 * @return Number of LBAs read, or 0 on error.
 */
uint32_t WiaReader::read(void *ptr, uint32_t lba_start, uint32_t lba_len)
{
	if (static_cast<uint64_t>(lba_start) + lba_len > m_lba_len) {
		// Out of range.
		errno = EINVAL;
		return 0;
	}

	uint8_t *ptr8 = static_cast<uint8_t*>(ptr);
	const uint64_t end = (static_cast<uint64_t>(lba_start) + lba_len) * LBA_SIZE;
	uint32_t length;
	for (uint64_t off = static_cast<uint64_t>(lba_start) * LBA_SIZE;
	     off < end; off += length, ptr8 += length) {
		if (off == 0) {
			// The embedded disc header takes precedence over the first raw group.
			length = static_cast<uint32_t>(m_discHeader.size());
			memcpy(ptr8, m_discHeader.data(), length);
		} else {
			const DataRegion *const region = findRegion(off);
			if (!region) {
				// Past every region the container describes.
				errno = EIO;
				return 0;
			}

			if (region->is_partition) {
				// Wii partition data: stored decrypted and with
				// every sector's hash block stripped, so serving
				// raw sectors means rebuilding the 2 MB hash group
				// this LBA falls in.
				uint32_t first_sector, total_sectors;
				if (!partitionGeometry(region->index, &first_sector, &total_sectors)) {
					errno = EIO;
					return 0;
				}
				const uint64_t part_off = static_cast<uint64_t>(first_sector) *
					WiaPartitionRebuilder::BLOCK_TOTAL_SIZE;
				const uint64_t part_size = static_cast<uint64_t>(total_sectors) *
					WiaPartitionRebuilder::BLOCK_TOTAL_SIZE;
				if (off < part_off || off - part_off >= part_size) {
					errno = EIO;
					return 0;
				}
				const uint64_t rel = off - part_off;
				const uint32_t group_idx = static_cast<uint32_t>(
					rel / WiaPartitionRebuilder::GROUP_RAW_SIZE);
				const uint32_t off_in_group = static_cast<uint32_t>(
					rel % WiaPartitionRebuilder::GROUP_RAW_SIZE);

				if (rebuildPartitionGroup(region->index, group_idx) != 0) {
					return 0;
				}

				// A whole LBA always fits inside one group: the
				// partition's raw start is 0x8000-aligned and
				// GROUP_RAW_SIZE is a multiple of LBA_SIZE.
				length = LBA_SIZE - static_cast<uint32_t>(off % LBA_SIZE);
				assert(off_in_group + length <= WiaPartitionRebuilder::GROUP_RAW_SIZE);
				memcpy(ptr8, m_groupCache.data() + off_in_group, length);
				continue;
			}

			const WiaRawDataEntry_t *const entry = &m_rawData[region->index];
			const uint64_t entry_data_offset = be64_to_cpu(entry->data_offset);
			const uint64_t entry_data_size = be64_to_cpu(entry->data_size);
			if (off < entry_data_offset) {
				// findRegion() only guarantees the region ends past
				// the offset, so a hole between regions lands here.
				// (Dolphin: ReadFromGroups()'s `*offset < data_offset`
				// check.)
				errno = EIO;
				return 0;
			}
			const uint32_t base_group_index = be32_to_cpu(entry->group_index);
			const uint32_t number_of_groups = be32_to_cpu(entry->number_of_groups);

			// Group boundaries are aligned to WIA_SECTOR_SIZE (not to
			// entry_data_offset itself): round the entry's start down to
			// a sector boundary and grow its size to compensate, exactly
			// as Dolphin's ReadFromGroups() does, before dividing by
			// chunk_size. Skipping this gives the right group index but
			// the wrong group boundaries whenever data_offset isn't
			// already chunk-size-aligned (verified against a real file:
			// this corpus's first raw data entry starts at byte 128).
			const uint64_t skipped = entry_data_offset % WIA_SECTOR_SIZE;
			const uint64_t adj_data_offset = entry_data_offset - skipped;
			const uint64_t adj_data_size = entry_data_size + skipped;

			const uint64_t pos_in_entry = off - adj_data_offset;
			const uint32_t group_idx_in_entry = static_cast<uint32_t>(pos_in_entry / m_chunkSize);
			if (group_idx_in_entry >= number_of_groups) {
				// Should have been caught by table validation at
				// construction time.
				errno = EIO;
				return 0;
			}
			const uint32_t group_idx = base_group_index + group_idx_in_entry;
			const uint32_t offset_in_group = static_cast<uint32_t>(pos_in_entry % m_chunkSize);

			const uint64_t group_base_offset = adj_data_offset +
				static_cast<uint64_t>(group_idx_in_entry) * m_chunkSize;
			const uint64_t adj_data_end = adj_data_offset + adj_data_size;
			uint32_t expected_size = m_chunkSize;
			if (group_base_offset + m_chunkSize > adj_data_end) {
				// Final (possibly short) group of this entry.
				expected_size = static_cast<uint32_t>(adj_data_end - group_base_offset);
			}

			// A range can end mid-LBA. Re-resolve the next byte rather than
			// returning padding or skipping an adjacent range in that sector.
			if (group_idx >= m_groups.size() || offset_in_group >= expected_size) {
				errno = EIO;
				return 0;
			}
			length = static_cast<uint32_t>(std::min<uint64_t>(
				end - off, expected_size - offset_in_group));
			const uint32_t size_mask = m_isRvz ? 0x7FFFFFFFU : 0xFFFFFFFFU;
			if ((be32_to_cpu(m_groups[group_idx].data_size) & size_mask) == 0) {
				// A zero group replaces the previous cache entry but needs no fill.
				m_chunkCacheIdx = ~0U;
				memset(ptr8, 0, length);
			} else {
				if (fetchGroup(group_idx, expected_size, group_base_offset, 0) != 0) {
					return 0;
				}
				memcpy(ptr8, m_chunkCache.data() + offset_in_group, length);
			}
		}
	}

	return lba_len;
}
