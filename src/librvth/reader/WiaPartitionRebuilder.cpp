/***************************************************************************
 * RVT-H Tool (librvth)                                                    *
 * WiaPartitionRebuilder.cpp: Wii partition raw-sector reconstruction.      *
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

#include "WiaPartitionRebuilder.hpp"
#include "byteswap.h"

// Nettle SHA-1
#include <nettle/sha1.h>

// C includes (C++ namespace)
#include <cerrno>
#include <cstring>

// The hash tree's shape is baked into Wii_Disc_Hashes_t; if any of these
// stop holding, every offset in this file is wrong.
static_assert(sizeof(Wii_Disc_Hashes_t) == WiaPartitionRebuilder::BLOCK_HEADER_SIZE,
	"Wii_Disc_Hashes_t is not one hash block");
static_assert(sizeof(Wii_Disc_Sector_t) == WiaPartitionRebuilder::BLOCK_TOTAL_SIZE,
	"Wii_Disc_Sector_t is not one raw sector");
static_assert(31 * 0x400 == WiaPartitionRebuilder::BLOCK_DATA_SIZE,
	"31 H0 hashes do not cover a sector's user data");
static_assert(WiaPartitionRebuilder::BLOCK_HEADER_SIZE % 16 == 0 &&
	WiaPartitionRebuilder::BLOCK_DATA_SIZE % 16 == 0,
	"AES-128-CBC requires both halves of a sector to be a multiple of 16 bytes");
static_assert(SHA1_DIGEST_SIZE == RVL_SHA1_DIGEST_SIZE, "SHA-1 digest size mismatch");

/**
 * Create a rebuilder for one partition.
 * @param title_key	[in] The partition's decrypted title key, 16 bytes.
 */
WiaPartitionRebuilder::WiaPartitionRebuilder(const uint8_t *title_key)
	: m_aesw(nullptr)
{
	if (!title_key) {
		errno = EINVAL;
		return;
	}

	// NOTE: Allocate the hash buffer before the AES context. If `new`
	// throws, the exception leaves the constructor and the destructor never
	// runs, so anything already acquired would leak.
	m_hashes.reset(new Wii_Disc_Hashes_t[BLOCKS_PER_GROUP]);

	AesCtx *const aesw = aesw_new();
	if (!aesw) {
		// errno was set by aesw_new().
		return;
	}
	if (aesw_set_key(aesw, title_key, 16) != 0) {
		aesw_free(aesw);
		errno = EINVAL;
		return;
	}
	m_aesw = aesw;
}

WiaPartitionRebuilder::~WiaPartitionRebuilder()
{
	if (m_aesw) {
		aesw_free(m_aesw);
	}
}

/**
 * Rebuild one 2 MB hash group.
 * @param out			[out] GROUP_RAW_SIZE bytes of raw encrypted sectors.
 * @param in			[in] GROUP_STRIPPED_SIZE bytes of stripped user data.
 * @param exceptions		[in] Hash-tree exceptions, group-relative offsets.
 * @param exception_count	[in] Number of entries in exceptions.
 * @return True on success; false on error (errno set).
 */
bool WiaPartitionRebuilder::rebuild(uint8_t *out, const uint8_t *in,
	const WiaHashException *exceptions, size_t exception_count)
{
	if (!m_aesw || !out || !in || (exception_count > 0 && !exceptions)) {
		errno = EINVAL;
		return false;
	}

	Wii_Disc_Hashes_t *const hashes = m_hashes.get();

	// Every byte of the hash block that isn't a hash we compute is zero:
	// pad_H0, pad_H1 and pad_H2. (Dolphin zeroes them individually as
	// padding_0/1/2; one memset up front is equivalent and covers the
	// case where an exception writes into padding and a later group
	// reuses the buffer.)
	memset(hashes, 0, BLOCKS_PER_GROUP * sizeof(Wii_Disc_Hashes_t));

	// H0: one SHA-1 per KB of each sector's user data.
	// H1: one SHA-1 per sector's H0 table, per 8-sector subgroup.
	// H2: one SHA-1 per subgroup's H1 table, per 8-subgroup group.
	// Every sector in a subgroup carries an identical copy of the H1
	// table, and every sector in the group an identical copy of the H2
	// table. (Dolphin: VolumeWii::HashGroup().)
	struct sha1_ctx sha1;
	for (size_t i = 0; i < BLOCKS_PER_GROUP; i++) {
		Wii_Disc_Hashes_t &h = hashes[i];
		const uint8_t *const sector = in + (i * BLOCK_DATA_SIZE);

		for (size_t j = 0; j < 31; j++) {
			sha1_init(&sha1);
			sha1_update(&sha1, 0x400, sector + (j * 0x400));
			sha1_digest(&sha1, h.H0[j]);
		}

		// H1 for this sector goes into the subgroup's first sector.
		const size_t h1_base = i & ~static_cast<size_t>(7);
		sha1_init(&sha1);
		sha1_update(&sha1, sizeof(h.H0), reinterpret_cast<const uint8_t*>(h.H0));
		sha1_digest(&sha1, hashes[h1_base].H1[i - h1_base]);

		if ((i % 8) == 7) {
			// Subgroup complete: replicate its H1 table into the
			// other 7 sectors, then hash it into H2.
			// NOTE: The H1 copies must happen before the H2 hash so
			// that this matches Dolphin, which hashes the *last*
			// sector's (freshly copied) H1 table.
			for (size_t j = 1; j < 8; j++) {
				memcpy(hashes[h1_base + j].H1, hashes[h1_base].H1,
					sizeof(hashes[h1_base].H1));
			}
			sha1_init(&sha1);
			sha1_update(&sha1, sizeof(hashes[h1_base].H1),
				reinterpret_cast<const uint8_t*>(hashes[h1_base].H1));
			sha1_digest(&sha1, hashes[0].H2[h1_base / 8]);
		}
	}

	// Replicate the H2 table into every sector of the group.
	for (size_t i = 1; i < BLOCKS_PER_GROUP; i++) {
		memcpy(hashes[i].H2, hashes[0].H2, sizeof(hashes[0].H2));
	}

	// Apply the container's hash exceptions. These override computed
	// hashes (and may write into the padding fields) for discs whose
	// stored hash tree doesn't match a straight recomputation.
	// (Dolphin: WIARVZFileReader::ApplyHashExceptions().)
	for (size_t i = 0; i < exception_count; i++) {
		const WiaHashException &e = exceptions[i];
		const size_t block_index = e.offset / BLOCK_HEADER_SIZE;
		const size_t offset_in_block = e.offset % BLOCK_HEADER_SIZE;
		if (block_index >= BLOCKS_PER_GROUP ||
		    offset_in_block + RVL_SHA1_DIGEST_SIZE > BLOCK_HEADER_SIZE)
		{
			// Would write outside the group's hash blocks.
			// NOTE: The group's hash blocks come to exactly 0x10000
			// bytes, so a uint16_t offset can never name a block past
			// the end -- the block_index half of this check is
			// defensive only (and is why Dolphin gets away with its
			// off-by-one `block_index > BLOCKS_PER_GROUP`). The
			// straddle check below it is the one a malformed file can
			// actually trip.
			errno = EIO;
			return false;
		}
		memcpy(reinterpret_cast<uint8_t*>(&hashes[block_index]) + offset_in_block,
			e.hash, RVL_SHA1_DIGEST_SIZE);
	}

	// Encrypt each sector: the hash block with a zero IV, then the user
	// data with the *encrypted* bytes at 0x3D0-0x3DF of the hash block as
	// its IV. (wii_sector.h:78; Dolphin: VolumeWii::EncryptGroup().)
	static const uint8_t zero_iv[16] = { 0 };
	for (size_t i = 0; i < BLOCKS_PER_GROUP; i++) {
		uint8_t *const dest = out + (i * BLOCK_TOTAL_SIZE);

		memcpy(dest, &hashes[i], BLOCK_HEADER_SIZE);
		if (aesw_set_iv(m_aesw, zero_iv, sizeof(zero_iv)) != 0 ||
		    aesw_encrypt(m_aesw, dest, BLOCK_HEADER_SIZE) != BLOCK_HEADER_SIZE)
		{
			errno = EIO;
			return false;
		}

		// dest[0x3D0] onwards is now ciphertext, which is what the
		// user-data IV is taken from.
		memcpy(dest + BLOCK_HEADER_SIZE, in + (i * BLOCK_DATA_SIZE), BLOCK_DATA_SIZE);
		if (aesw_set_iv(m_aesw, dest + 0x3D0, 16) != 0 ||
		    aesw_encrypt(m_aesw, dest + BLOCK_HEADER_SIZE, BLOCK_DATA_SIZE) != BLOCK_DATA_SIZE)
		{
			errno = EIO;
			return false;
		}
	}

	return true;
}

/**
 * Parse a WIA/RVZ chunk's exception-list region.
 * @param data		[in] Start of the exception-list region.
 * @param size		[in] Bytes available at data.
 * @param list_count	[in] Number of exception lists present.
 * @param align4	[in] True if the region is padded to a 4-byte boundary.
 * @param lists		[out] Parsed lists, offsets in host byte order.
 * @param region_size	[out] Total bytes of data consumed.
 * @return True on success; false on error (errno set).
 */
bool WiaPartitionRebuilder::parseExceptionLists(const uint8_t *data, size_t size,
	uint32_t list_count, bool align4,
	std::vector<std::vector<WiaHashException> > *lists,
	size_t *region_size)
{
	if (!data || !lists || !region_size) {
		errno = EINVAL;
		return false;
	}

	lists->clear();
	lists->resize(list_count);

	size_t pos = 0;
	for (uint32_t i = 0; i < list_count; i++) {
		if (size - pos < sizeof(uint16_t)) {
			// Not even room for the entry count.
			errno = EIO;
			return false;
		}
		uint16_t count;
		memcpy(&count, data + pos, sizeof(count));
		count = be16_to_cpu(count);

		size_t list_size = sizeof(uint16_t) +
			(static_cast<size_t>(count) * HASH_EXCEPTION_ENTRY_SIZE);
		if (align4 && i == list_count - 1) {
			// Only the last list of an uncompressed region is padded,
			// so that the region as a whole ends 4-byte aligned.
			// (Dolphin: HandleExceptions()'s `align` path, which
			// triggers when m_exception_lists has counted down to 1.)
			list_size = ((pos + list_size + 3) & ~static_cast<size_t>(3)) - pos;
		}
		if (list_size > size - pos) {
			// The list runs past the end of the available bytes.
			errno = EIO;
			return false;
		}

		std::vector<WiaHashException> &out = (*lists)[i];
		out.resize(count);
		const uint8_t *p = data + pos + sizeof(uint16_t);
		for (uint16_t j = 0; j < count; j++, p += HASH_EXCEPTION_ENTRY_SIZE) {
			uint16_t off;
			memcpy(&off, p, sizeof(off));
			out[j].offset = be16_to_cpu(off);
			memcpy(out[j].hash, p + sizeof(uint16_t), RVL_SHA1_DIGEST_SIZE);
		}

		pos += list_size;
	}

	*region_size = pos;
	return true;
}
