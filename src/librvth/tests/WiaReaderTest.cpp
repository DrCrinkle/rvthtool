/***************************************************************************
 * RVT-H Tool (librvth/tests)                                              *
 * WiaReaderTest.cpp: WiaReader unit tests.                                *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "librvth/reader/WiaPartitionRebuilder.hpp"
#include "librvth/reader/wia_structs.h"
#include "librvth/RefFile.hpp"
#include "librvth/rvth.hpp"
#include "libwiicrypto/aesw.h"
#include "libwiicrypto/wii_sector.h"
#include "libwiicrypto/byteswap.h"
#include <nettle/sha1.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#ifdef _WIN32
#  include <io.h>
#  define unlink _unlink
#else
#  include <unistd.h>
#endif

/** WiaPartitionRebuilder tests **/

// Real images can have entirely empty exception lists. Synthetic cases
// exercise entry decoding, group-relative offsets and overrides.

namespace {

static const uint8_t kTestKey[16] = {
	0x67, 0xC6, 0x69, 0x73, 0x51, 0xFF, 0x4A, 0xEC,
	0x29, 0xCD, 0xBA, 0xAB, 0xF2, 0xFB, 0xE3, 0x46
};

// Deterministic filler; anything but constant bytes will do, since the point
// is that the hashes over it are input-dependent.
static void fillPattern(uint8_t *buf, size_t size, uint32_t seed)
{
	uint32_t x = seed;
	for (size_t i = 0; i < size; i++) {
		x = (x * 1103515245U) + 12345U;
		buf[i] = static_cast<uint8_t>(x >> 16);
	}
}

static std::array<uint8_t, SHA1_DIGEST_SIZE> sha1Of(const void *data, size_t size)
{
	struct sha1_ctx ctx;
	std::array<uint8_t, SHA1_DIGEST_SIZE> digest{};
	sha1_init(&ctx);
	sha1_update(&ctx, size, static_cast<const uint8_t*>(data));
	sha1_digest(&ctx, digest.data());
	return digest;
}

// Undo what WiaPartitionRebuilder::rebuild() did to one sector: the hash
// block decrypts with a zero IV, the user data with the *encrypted* bytes at
// 0x3D0-0x3DF of the hash block. (wii_sector.h:78)
static void decryptSector(const uint8_t *raw, Wii_Disc_Sector_t *out)
{
	AesCtx *const aesw = aesw_new();
	ASSERT_NE(nullptr, aesw);
	ASSERT_EQ(0, aesw_set_key(aesw, kTestKey, sizeof(kTestKey)));

	uint8_t iv[16];
	memcpy(iv, raw + 0x3D0, sizeof(iv));

	static const uint8_t zero_iv[16] = { 0 };
	memcpy(out, raw, sizeof(*out));
	EXPECT_EQ(0, aesw_set_iv(aesw, zero_iv, sizeof(zero_iv)));
	EXPECT_EQ(sizeof(out->hashes), aesw_decrypt(aesw,
		reinterpret_cast<uint8_t*>(&out->hashes), sizeof(out->hashes)));
	EXPECT_EQ(0, aesw_set_iv(aesw, iv, sizeof(iv)));
	EXPECT_EQ(sizeof(out->data), aesw_decrypt(aesw, out->data, sizeof(out->data)));

	aesw_free(aesw);
}

// Build one exception list region: a big-endian uint16_t count followed by
// that many 22-byte {big-endian uint16_t offset, 20-byte SHA-1} records.
static void appendExceptionList(std::vector<uint8_t> *buf,
	const std::vector<std::pair<uint16_t, uint8_t> > &entries)
{
	const uint16_t count = static_cast<uint16_t>(entries.size());
	buf->push_back(static_cast<uint8_t>(count >> 8));
	buf->push_back(static_cast<uint8_t>(count & 0xFF));
	for (const auto &e : entries) {
		buf->push_back(static_cast<uint8_t>(e.first >> 8));
		buf->push_back(static_cast<uint8_t>(e.first & 0xFF));
		buf->insert(buf->end(), RVL_SHA1_DIGEST_SIZE, e.second);
	}
}

}  // namespace

TEST(WiaPartitionRebuilderTest, RebuildProducesSelfConsistentHashTree)
{
	std::vector<uint8_t> in(WiaPartitionRebuilder::GROUP_STRIPPED_SIZE);
	std::vector<uint8_t> out(WiaPartitionRebuilder::GROUP_RAW_SIZE);
	fillPattern(in.data(), in.size(), 0x1234567U);

	WiaPartitionRebuilder rb(kTestKey);
	ASSERT_TRUE(rb.isOpen());
	ASSERT_TRUE(rb.rebuild(out.data(), in.data(), nullptr, 0));

	// Decrypt every sector, then check the tree from the leaves up.
	std::unique_ptr<Wii_Disc_Sector_t[]> dec(new Wii_Disc_Sector_t[64]);
	for (size_t i = 0; i < 64; i++) {
		decryptSector(out.data() + (i * WiaPartitionRebuilder::BLOCK_TOTAL_SIZE), &dec[i]);
		ASSERT_FALSE(HasFatalFailure());
	}

	static const uint8_t zeros[32] = { 0 };
	for (size_t i = 0; i < 64; i++) {
		const Wii_Disc_Hashes_t &h = dec[i].hashes;
		const uint8_t *const sector = in.data() + (i * WiaPartitionRebuilder::BLOCK_DATA_SIZE);

		// The user data must come back unchanged.
		EXPECT_EQ(0, memcmp(dec[i].data, sector, sizeof(dec[i].data)))
			<< "user data mismatch in sector " << i;

		// H0: one SHA-1 per KB of user data.
		for (size_t j = 0; j < 31; j++) {
			EXPECT_EQ(0, memcmp(h.H0[j],
				sha1Of(sector + (j * 0x400), 0x400).data(), RVL_SHA1_DIGEST_SIZE))
				<< "H0[" << j << "] mismatch in sector " << i;
		}

		// H1: one SHA-1 per sector's H0 table, replicated across the
		// 8-sector subgroup.
		const size_t h1_base = i & ~static_cast<size_t>(7);
		for (size_t j = 0; j < 8; j++) {
			EXPECT_EQ(0, memcmp(h.H1[j],
				sha1Of(dec[h1_base + j].hashes.H0, sizeof(h.H0)).data(),
				RVL_SHA1_DIGEST_SIZE))
				<< "H1[" << j << "] mismatch in sector " << i;
		}

		// H2: one SHA-1 per subgroup's H1 table, replicated across the
		// whole group.
		for (size_t j = 0; j < 8; j++) {
			EXPECT_EQ(0, memcmp(h.H2[j],
				sha1Of(dec[j * 8].hashes.H1, sizeof(h.H1)).data(),
				RVL_SHA1_DIGEST_SIZE))
				<< "H2[" << j << "] mismatch in sector " << i;
		}

		// Padding is zero.
		EXPECT_EQ(0, memcmp(h.pad_H0, zeros, sizeof(h.pad_H0))) << "pad_H0, sector " << i;
		EXPECT_EQ(0, memcmp(h.pad_H1, zeros, sizeof(h.pad_H1))) << "pad_H1, sector " << i;
		EXPECT_EQ(0, memcmp(h.pad_H2, zeros, sizeof(h.pad_H2))) << "pad_H2, sector " << i;
	}
}

TEST(WiaPartitionRebuilderTest, ExceptionsOverrideComputedHashes)
{
	std::vector<uint8_t> in(WiaPartitionRebuilder::GROUP_STRIPPED_SIZE);
	std::vector<uint8_t> out(WiaPartitionRebuilder::GROUP_RAW_SIZE);
	fillPattern(in.data(), in.size(), 0x89ABCDEFU);

	// Sector 3's H0[2], sector 5's pad_H0 (exceptions may target padding),
	// and two entries at the same offset so that the later one wins --
	// exceptions are applied in list order.
	const uint16_t off_h0 = static_cast<uint16_t>((3 * 0x400) + (2 * RVL_SHA1_DIGEST_SIZE));
	const uint16_t off_pad = static_cast<uint16_t>((5 * 0x400) +
		offsetof(Wii_Disc_Hashes_t, pad_H0));
	const uint16_t off_h2 = static_cast<uint16_t>((7 * 0x400) +
		offsetof(Wii_Disc_Hashes_t, H2) + (1 * RVL_SHA1_DIGEST_SIZE));

	std::vector<WiaHashException> exc(4);
	exc[0].offset = off_h0;	memset(exc[0].hash, 0xAB, RVL_SHA1_DIGEST_SIZE);
	exc[1].offset = off_pad;	memset(exc[1].hash, 0xCD, RVL_SHA1_DIGEST_SIZE);
	exc[2].offset = off_h2;	memset(exc[2].hash, 0x11, RVL_SHA1_DIGEST_SIZE);
	exc[3].offset = off_h2;	memset(exc[3].hash, 0x22, RVL_SHA1_DIGEST_SIZE);

	WiaPartitionRebuilder rb(kTestKey);
	ASSERT_TRUE(rb.isOpen());
	ASSERT_TRUE(rb.rebuild(out.data(), in.data(), exc.data(), exc.size()));

	Wii_Disc_Sector_t s3, s5, s7;
	decryptSector(out.data() + (3 * WiaPartitionRebuilder::BLOCK_TOTAL_SIZE), &s3);
	decryptSector(out.data() + (5 * WiaPartitionRebuilder::BLOCK_TOTAL_SIZE), &s5);
	decryptSector(out.data() + (7 * WiaPartitionRebuilder::BLOCK_TOTAL_SIZE), &s7);
	ASSERT_FALSE(HasFatalFailure());

	uint8_t want[RVL_SHA1_DIGEST_SIZE];
	memset(want, 0xAB, sizeof(want));
	EXPECT_EQ(0, memcmp(s3.hashes.H0[2], want, sizeof(want))) << "H0 exception not applied";
	memset(want, 0xCD, sizeof(want));
	EXPECT_EQ(0, memcmp(s5.hashes.pad_H0, want, sizeof(want)))
		<< "padding exception not applied";
	static const uint8_t zeros[RVL_SHA1_DIGEST_SIZE] = { 0 };
	EXPECT_EQ(0, memcmp(s3.hashes.pad_H0, zeros, sizeof(zeros)))
		<< "an exception on one sector's padding leaked into another";
	memset(want, 0x22, sizeof(want));
	EXPECT_EQ(0, memcmp(s7.hashes.H2[1], want, sizeof(want)))
		<< "later exception at the same offset must win";

	// Neighbouring hashes must still be the computed ones.
	const uint8_t *const sector3 = in.data() + (3 * WiaPartitionRebuilder::BLOCK_DATA_SIZE);
	for (size_t j = 0; j < 31; j++) {
		if (j == 2) continue;
		EXPECT_EQ(0, memcmp(s3.hashes.H0[j],
			sha1Of(sector3 + (j * 0x400), 0x400).data(), RVL_SHA1_DIGEST_SIZE))
			<< "H0[" << j << "] was disturbed by an exception";
	}
}

TEST(WiaPartitionRebuilderTest, RebuildRejectsOutOfRangeExceptions)
{
	std::vector<uint8_t> in(WiaPartitionRebuilder::GROUP_STRIPPED_SIZE);
	std::vector<uint8_t> out(WiaPartitionRebuilder::GROUP_RAW_SIZE);

	WiaPartitionRebuilder rb(kTestKey);
	ASSERT_TRUE(rb.isOpen());

	// A hash that straddles the end of a hash block. (The group's 64 hash
	// blocks come to exactly 0x10000 bytes, so a uint16_t offset can never
	// name a block past the end -- rebuild()'s block-index check is
	// unreachable from here, and is why Dolphin gets away with its
	// off-by-one `block_index > BLOCKS_PER_GROUP`. This is the bound a
	// malformed file can actually cross.)
	WiaHashException e{};
	e.offset = static_cast<uint16_t>(0x400 - (RVL_SHA1_DIGEST_SIZE - 1));
	EXPECT_FALSE(rb.rebuild(out.data(), in.data(), &e, 1));

	// Exactly the last hash-sized slot in the last block is fine.
	e.offset = static_cast<uint16_t>((64 * 0x400) - RVL_SHA1_DIGEST_SIZE);
	EXPECT_TRUE(rb.rebuild(out.data(), in.data(), &e, 1));
}

TEST(WiaPartitionRebuilderTest, ParseExceptionListsCompressedLayout)
{
	// Two lists, no padding: this is how the lists appear at the front of a
	// chunk's *decompressed* bytes when the container codec is a real
	// stream codec.
	std::vector<uint8_t> buf;
	appendExceptionList(&buf, {{0x0014, 0x11}, {0x0428, 0x22}});
	appendExceptionList(&buf, {});
	appendExceptionList(&buf, {{0xFC00, 0x33}});
	const size_t exact = buf.size();
	// Trailing payload bytes must not be consumed.
	buf.insert(buf.end(), 64, 0x5A);

	std::vector<std::vector<WiaHashException> > lists;
	size_t region = 0;
	ASSERT_TRUE(WiaPartitionRebuilder::parseExceptionLists(buf.data(), buf.size(),
		3, false, &lists, &region));
	EXPECT_EQ(exact, region);
	ASSERT_EQ(3U, lists.size());
	ASSERT_EQ(2U, lists[0].size());
	EXPECT_EQ(0U, lists[1].size());
	ASSERT_EQ(1U, lists[2].size());

	EXPECT_EQ(0x0014U, lists[0][0].offset);
	EXPECT_EQ(0x11, lists[0][0].hash[0]);
	EXPECT_EQ(0x11, lists[0][0].hash[RVL_SHA1_DIGEST_SIZE - 1]);
	EXPECT_EQ(0x0428U, lists[0][1].offset);
	EXPECT_EQ(0x22, lists[0][1].hash[0]);
	EXPECT_EQ(0xFC00U, lists[2][0].offset);
	EXPECT_EQ(0x33, lists[2][0].hash[0]);
}

TEST(WiaPartitionRebuilderTest, ParseExceptionListsUncompressedIsPaddedTo4)
{
	// One empty list is 2 bytes on the wire, but when the lists are stored
	// uncompressed the region is padded so it ends 4-byte aligned -- which
	// is why an uncompressed corpus group's on-disk size is payload + 4,
	// not payload + 2.
	std::vector<uint8_t> buf;
	appendExceptionList(&buf, {});
	buf.insert(buf.end(), 8, 0x00);

	std::vector<std::vector<WiaHashException> > lists;
	size_t region = 0;
	ASSERT_TRUE(WiaPartitionRebuilder::parseExceptionLists(buf.data(), buf.size(),
		1, true, &lists, &region));
	EXPECT_EQ(4U, region);
	ASSERT_EQ(1U, lists.size());
	EXPECT_EQ(0U, lists[0].size());

	// Only the last list is padded, so two empty lists come to 2 + 2 -> 4.
	std::vector<uint8_t> buf2;
	appendExceptionList(&buf2, {});
	appendExceptionList(&buf2, {});
	buf2.insert(buf2.end(), 8, 0x00);
	ASSERT_TRUE(WiaPartitionRebuilder::parseExceptionLists(buf2.data(), buf2.size(),
		2, true, &lists, &region));
	EXPECT_EQ(4U, region);

	// ...and one 22-byte entry makes 2 + 22 == 24, already aligned.
	std::vector<uint8_t> buf3;
	appendExceptionList(&buf3, {{0x0000, 0x77}});
	buf3.insert(buf3.end(), 8, 0x00);
	ASSERT_TRUE(WiaPartitionRebuilder::parseExceptionLists(buf3.data(), buf3.size(),
		1, true, &lists, &region));
	EXPECT_EQ(24U, region);
	ASSERT_EQ(1U, lists[0].size());
	EXPECT_EQ(0x77, lists[0][0].hash[0]);
}

TEST(WiaPartitionRebuilderTest, ParseExceptionListsRejectsTruncatedRegion)
{
	std::vector<std::vector<WiaHashException> > lists;
	size_t region = 0;

	// A count with no room for the entries it claims.
	std::vector<uint8_t> buf;
	appendExceptionList(&buf, {{0x0000, 0x01}, {0x0020, 0x02}});
	buf.resize(buf.size() - 1);
	EXPECT_FALSE(WiaPartitionRebuilder::parseExceptionLists(buf.data(), buf.size(),
		1, false, &lists, &region));

	// Not even room for the count.
	const uint8_t one_byte = 0;
	EXPECT_FALSE(WiaPartitionRebuilder::parseExceptionLists(&one_byte, 1,
		1, false, &lists, &region));

	// A second list that isn't there.
	std::vector<uint8_t> buf2;
	appendExceptionList(&buf2, {});
	EXPECT_FALSE(WiaPartitionRebuilder::parseExceptionLists(buf2.data(), buf2.size(),
		2, false, &lists, &region));

	// Padding that runs off the end.
	EXPECT_FALSE(WiaPartitionRebuilder::parseExceptionLists(buf2.data(), buf2.size(),
		1, true, &lists, &region));
}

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
	fprintf(stderr, "librvth test suite: WiaReader tests.\n\n");
	fflush(nullptr);

	// coverity[fun_call_w_exception]: uncaught exceptions cause nonzero exit anyway, so don't warn.
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
