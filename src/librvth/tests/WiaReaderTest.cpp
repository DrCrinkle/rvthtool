/***************************************************************************
 * RVT-H Tool (librvth/tests)                                              *
 * WiaReaderTest.cpp: WiaReader unit tests.                                *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "librvth/reader/WiaReader.hpp"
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

namespace {

static const char *corpusFile()
{
	return getenv("RVTH_TEST_RVZ");
}

TEST(WiaReaderTest, IsSupportedAcceptsRvzMagic)
{
	std::array<uint8_t, 4096> sbuf{};
	sbuf[0] = 'R'; sbuf[1] = 'V'; sbuf[2] = 'Z'; sbuf[3] = 0x01;
	EXPECT_TRUE(WiaReader::isSupported(sbuf.data(), sbuf.size()));
}

TEST(WiaReaderTest, IsSupportedAcceptsWiaMagic)
{
	std::array<uint8_t, 4096> sbuf{};
	sbuf[0] = 'W'; sbuf[1] = 'I'; sbuf[2] = 'A'; sbuf[3] = 0x01;
	EXPECT_TRUE(WiaReader::isSupported(sbuf.data(), sbuf.size()));
}

TEST(WiaReaderTest, IsSupportedRejectsOtherFormats)
{
	std::array<uint8_t, 4096> sbuf{};
	// CISO magic must not be claimed by this reader.
	sbuf[0] = 'C'; sbuf[1] = 'I'; sbuf[2] = 'S'; sbuf[3] = 'O';
	EXPECT_FALSE(WiaReader::isSupported(sbuf.data(), sbuf.size()));
	std::array<uint8_t, 4096> zero{};
	EXPECT_FALSE(WiaReader::isSupported(zero.data(), zero.size()));
}

// The disc header lives in header 2 and is stored uncompressed, so this passes
// as soon as the container parses -- before any group decompression works.
TEST(WiaReaderTest, ReadsDiscHeaderFromRealFile)
{
	const char *path = corpusFile();
	if (!path) GTEST_SKIP() << "RVTH_TEST_RVZ not set";

	RefFilePtr f(new RefFile(path));
	ASSERT_TRUE(f->isOpen());
	WiaReader reader(f, 0, 0);
	ASSERT_TRUE(reader.isOpen());

	// LBA 0 holds the 0x80-byte disc header. Compare the game ID against
	// what dolphin-tool reports for the same file.
	std::array<uint8_t, 512> lba0{};
	ASSERT_EQ(1U, reader.read(lba0.data(), 0, 1));

	std::string cmd = std::string("dolphin-tool header -i \"") + path + "\"";
	FILE *p = popen(cmd.c_str(), "r");
	ASSERT_NE(nullptr, p);
	std::string out;
	char buf[256];
	while (fgets(buf, sizeof(buf), p)) out += buf;
	pclose(p);

	const std::string want_id(reinterpret_cast<const char*>(lba0.data()), 6);
	EXPECT_NE(std::string::npos, out.find(want_id))
		<< "reader game ID '" << want_id << "' not in dolphin-tool output:\n" << out;
}

TEST(WiaReaderTest, LbaLenMatchesIsoSizeFromHeader)
{
	const char *path = corpusFile();
	if (!path) GTEST_SKIP() << "RVTH_TEST_RVZ not set";

	RefFilePtr f(new RefFile(path));
	ASSERT_TRUE(f->isOpen());
	WiaReader reader(f, 0, 0);
	ASSERT_TRUE(reader.isOpen());

	// Logical image sizes vary even for single-layer discs. Read the
	// expected length directly from the container header.
	FILE *raw = fopen(path, "rb");
	ASSERT_NE(nullptr, raw);
	WiaHeader1_t h1;
	ASSERT_EQ(1U, fread(&h1, sizeof(h1), 1, raw));
	fclose(raw);
	const uint64_t want = be64_to_cpu(h1.iso_file_size);

	const uint64_t bytes = static_cast<uint64_t>(reader.lba_len()) * 512U;
	EXPECT_EQ(want, bytes);
}

// Regression test for the openGcm() truncation bug: every direct
// `WiaReader reader(f, 0, 0)` construction above bypasses the real trigger,
// because lba_len == 0 already told the old code to fall back to the
// header. The actual bug only showed up through RvtHPrivate::openGcm()
// (rvth_p.cpp), which opens standalone disc images via:
//   reader = Reader::open(f_img, 0, BYTES_TO_LBA(len));
// where `len` is the compressed file size, not the logical image size.
// Exercise the public RvtH API used by `rvthtool list`.
TEST(WiaReaderTest, ImageLengthComesFromHeaderNotFileSize)
{
	const char *path = corpusFile();
	if (!path) GTEST_SKIP() << "RVTH_TEST_RVZ not set";

	int err = 0;
	RvtH rvth(path, &err);
	ASSERT_TRUE(rvth.isOpen()) << "RvtH failed to open " << path << ": " << err;

	int bankErr = 0;
	const RvtH_BankEntry *entry = rvth.bankEntry(0, &bankErr);
	ASSERT_NE(nullptr, entry) << "bankEntry(0) failed: " << bankErr;

	// 9193984 LBAs == 4707319808 bytes, from WiaHeader1_t.iso_file_size.
	// The pre-fix code reported 705706 LBAs here (the compressed file
	// size that openGcm() passes in as the constructor's lba_len).
	EXPECT_EQ(9193984U, entry->lba_len);
}

TEST(WiaReaderTest, WriteIsRejected)
{
	const char *path = corpusFile();
	if (!path) GTEST_SKIP() << "RVTH_TEST_RVZ not set";
	RefFilePtr f(new RefFile(path));
	ASSERT_TRUE(f->isOpen());
	WiaReader reader(f, 0, 0);
	ASSERT_TRUE(reader.isOpen());
	std::array<uint8_t, 512> buf{};
	errno = 0;
	EXPECT_EQ(0U, reader.write(buf.data(), 0, 1));
	EXPECT_EQ(EROFS, errno);
}

// dolphin-tool never produces a WIA+ZSTD file (its CLI rejects the
// combination outright) or any PURGE-codec file at all (PURGE isn't one of
// its `-c` choices, so PURGE is deliberately unsupported here -- see
// WiaDecompressor.hpp), so the matrix has no real file to exercise
// WiaReader's rejection of these combinations. Build the smallest possible
// valid-shaped container by hand instead -- zero partition/raw-data/group
// entries, so none of the entry tables need real (codec-compressed)
// content -- and confirm each combination is rejected before any of that
// machinery would even run.
namespace {

static std::array<uint8_t, SHA1_DIGEST_SIZE> sha1OfBytes(const void *data, size_t size)
{
	struct sha1_ctx ctx;
	std::array<uint8_t, SHA1_DIGEST_SIZE> digest{};
	sha1_init(&ctx);
	sha1_update(&ctx, size, static_cast<const uint8_t*>(data));
	sha1_digest(&ctx, digest.data());
	return digest;
}

// A minimal but internally-consistent WIA/RVZ header: no partitions, no raw
// data, no groups, so Steps 7/7b never touch the container codec at all --
// isolating the container/codec check itself (WiaReader.cpp, right after
// the isAvailable() check) from everything downstream of it.
static std::vector<uint8_t> buildMinimalContainer(bool isRvz, uint32_t codec, uint32_t chunk_size)
{
	WiaHeader2_t h2{};
	h2.disc_type = cpu_to_be32(2);	// Wii
	h2.compression_type = cpu_to_be32(codec);
	h2.chunk_size = cpu_to_be32(chunk_size);
	const uint8_t no_bytes = 0;
	const auto empty_hash = sha1OfBytes(&no_bytes, 0);
	static_assert(sizeof(h2.partition_entries_hash) == SHA1_DIGEST_SIZE, "hash size mismatch");
	memcpy(h2.partition_entries_hash, empty_hash.data(), sizeof(h2.partition_entries_hash));

	WiaHeader1_t h1{};
	h1.magic = cpu_to_be32(isRvz ? RVZ_MAGIC : WIA_MAGIC);
	h1.header_2_size = cpu_to_be32(sizeof(h2));
	const auto h2_hash = sha1OfBytes(&h2, sizeof(h2));
	static_assert(sizeof(h1.header_2_hash) == SHA1_DIGEST_SIZE, "hash size mismatch");
	memcpy(h1.header_2_hash, h2_hash.data(), sizeof(h1.header_2_hash));
	h1.iso_file_size = cpu_to_be64(static_cast<uint64_t>(32768));

	std::vector<uint8_t> buf(sizeof(h1) + sizeof(h2));
	memcpy(buf.data(), &h1, sizeof(h1));
	memcpy(buf.data() + sizeof(h1), &h2, sizeof(h2));
	return buf;
}

// Writes `bytes` to a scratch file and reports whether WiaReader accepts it.
static bool tryOpen(const std::string &scratch, const char *name, const std::vector<uint8_t> &bytes)
{
	const std::string path = scratch + "/" + name;
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	const size_t written = fwrite(bytes.data(), 1, bytes.size(), f);
	fclose(f);
	if (written != bytes.size()) {
		unlink(path.c_str());
		return false;
	}

	RefFilePtr rf(new RefFile(path.c_str()));
	bool ok = false;
	if (rf->isOpen()) {
		WiaReader reader(rf, 0, 0);
		ok = reader.isOpen();
	}
	unlink(path.c_str());
	return ok;
}

}  // namespace

TEST(WiaReaderTest, RejectsImpossibleContainerCodecCombinations)
{
	const char *scratch = getenv("RVTH_TEST_SCRATCH");
	if (!scratch) GTEST_SKIP() << "RVTH_TEST_SCRATCH not set";

	// ZSTD postdates WIA and only RVZ ever selects it.
	EXPECT_FALSE(tryOpen(scratch, "reject-wia-zstd.wia",
		buildMinimalContainer(false, WIA_CODEC_ZSTD, 2097152)))
		<< "WIA container must reject WIA_CODEC_ZSTD";

	// PURGE is deliberately unsupported everywhere (see
	// WiaDecompressor.hpp): dolphin-tool cannot produce a PURGE-codec
	// file, so a decoder for it could never be validated against real or
	// generatable test material. A WIA file declaring it must be
	// rejected at construction, not misparsed -- and the same goes for
	// an RVZ file claiming it, even though PURGE was never valid there
	// to begin with.
	EXPECT_FALSE(tryOpen(scratch, "reject-wia-purge.wia",
		buildMinimalContainer(false, WIA_CODEC_PURGE, 2097152)))
		<< "WIA container must reject WIA_CODEC_PURGE";
	EXPECT_FALSE(tryOpen(scratch, "reject-rvz-purge.rvz",
		buildMinimalContainer(true, WIA_CODEC_PURGE, 2097152)))
		<< "RVZ container must reject WIA_CODEC_PURGE";

	// The same codecs the other way around, plus NONE on both
	// containers, must still be accepted -- the checks must not be
	// overly broad.
	EXPECT_TRUE(tryOpen(scratch, "accept-rvz-zstd.rvz",
		buildMinimalContainer(true, WIA_CODEC_ZSTD, 2097152)));
	EXPECT_TRUE(tryOpen(scratch, "accept-wia-none.wia",
		buildMinimalContainer(false, WIA_CODEC_NONE, 2097152)));
	EXPECT_TRUE(tryOpen(scratch, "accept-rvz-none.rvz",
		buildMinimalContainer(true, WIA_CODEC_NONE, 32768)));
}

// A raw range ends partway through a sector. The next range starts there,
// but its stored group is aligned down to the preceding 32 KiB boundary.
TEST(WiaReaderTest, RawSpansRespectGroupBoundariesAndFailedFills)
{
	constexpr uint32_t chunk = 32768;
	constexpr uint32_t split = chunk + 123;
	constexpr uint32_t payload = 4096;
	constexpr uint32_t image_size = 2 * chunk + 1024;
	auto bytes = buildMinimalContainer(true, WIA_CODEC_NONE, chunk);
	WiaHeader1_t h1;
	WiaHeader2_t h2;
	memcpy(&h1, bytes.data(), sizeof(h1));
	memcpy(&h2, bytes.data() + sizeof(h1), sizeof(h2));
	h1.iso_file_size = cpu_to_be64(image_size);
	h2.disc_type = cpu_to_be32(1);
	memset(h2.disc_header, 0x42, sizeof(h2.disc_header));
	WiaRawDataEntry_t raw[2]{};
	raw[0].data_offset = cpu_to_be64(128);
	raw[0].data_size = cpu_to_be64(split - 128);
	raw[0].number_of_groups = cpu_to_be32(2);
	raw[1].data_offset = cpu_to_be64(split);
	raw[1].group_index = cpu_to_be32(2);
	raw[1].number_of_groups = cpu_to_be32(2);
	WiaRvzGroupEntry_t groups[4]{};
	groups[2].data_offset = cpu_to_be32(payload / 4);
	groups[2].data_size = cpu_to_be32(chunk);
	groups[3].data_size = cpu_to_be32(0x80000000U); // Flagged, but zero bytes.
	h2.number_of_raw_data_entries = cpu_to_be32(2);
	h2.raw_data_entries_offset = cpu_to_be64(512);
	h2.raw_data_entries_size = cpu_to_be32(sizeof(raw));
	h2.number_of_group_entries = cpu_to_be32(4);
	h2.group_entries_offset = cpu_to_be64(1024);
	h2.group_entries_size = cpu_to_be32(sizeof(groups));
	const auto digest = sha1OfBytes(&h2, sizeof(h2));
	memcpy(h1.header_2_hash, digest.data(), digest.size());
	bytes.resize(payload + chunk, 0x83);
	memcpy(bytes.data(), &h1, sizeof(h1));
	memcpy(bytes.data() + sizeof(h1), &h2, sizeof(h2));

	memcpy(bytes.data() + 1024, groups, sizeof(groups));
	for (const unsigned int missing : {0U, 1U, 512U}) {
		SCOPED_TRACE(missing);
		raw[1].data_size = cpu_to_be64(image_size - split - missing);
		memcpy(bytes.data() + 512, raw, sizeof(raw));
		// Truncate the stored payload as well for the whole-sector gap case.
		const size_t size = bytes.size() - (missing == 512 ? 1 : 0);
		RefFilePtr rf(new RefFile(_T(""), std::tmpfile()));
		ASSERT_TRUE(rf->isOpen());
		ASSERT_EQ(size, rf->write(bytes.data(), 1, size));
		ASSERT_EQ(0, rf->flush());
		WiaReader reader(rf, 0, 0);
		ASSERT_TRUE(reader.isOpen());
		std::vector<uint8_t> out(image_size, 0xCC);
		if (missing == 0) {
			ASSERT_EQ(0, reader.readExact(out.data(), 0, image_size / 512));
			std::vector<uint8_t> expected(image_size, 0);
			std::fill_n(expected.begin(), 128, 0x42);
			std::fill(expected.begin() + split, expected.begin() + 2 * chunk, 0x83);
			EXPECT_EQ(expected, out);
		} else {
			// A hole is not an explicit zero, even inside the final sector.
			EXPECT_EQ(-EIO, reader.readExact(out.data(), image_size / 512 - 1, 1));
		}
		if (missing == 512) {
			// Even a one-sector read requires the complete stored group.
			EXPECT_EQ(-EIO, reader.readExact(out.data(), chunk / 512 + 1, 1));
			EXPECT_EQ(-EIO, reader.readExact(out.data(), chunk / 512 + 1, 1));
			ASSERT_EQ(0, rf->seeko(0, SEEK_END));
			ASSERT_EQ(1U, rf->write(&bytes.back(), 1, 1));
			ASSERT_EQ(0, rf->flush());
		}
		// Retry with the same reader, crossing from the stored tail into zeros.
		std::fill_n(out.begin(), 1024, 0xCC);
		ASSERT_EQ(0, reader.readExact(out.data(), 2 * chunk / 512 - 1, 2));
		EXPECT_TRUE(std::all_of(out.begin(), out.begin() + 512, [](uint8_t x) { return x == 0x83; }));
		EXPECT_TRUE(std::all_of(out.begin() + 512, out.begin() + 1024, [](uint8_t x) { return x == 0; }));
	}
}

// Byte-exactness gate. Converts the corpus file to a raw ISO with
// dolphin-tool, then streams our reconstruction and compares it.
// This is the test that decides whether the feature works.
//
// RVTH_TEST_SCRATCH needs space for a 4.7–8.5 GB reference ISO.
TEST(WiaReaderTest, FullImageMatchesDolphinConversion)
{
	const char *path = corpusFile();
	if (!path) GTEST_SKIP() << "RVTH_TEST_RVZ not set";
	const char *scratch = getenv("RVTH_TEST_SCRATCH");
	if (!scratch) GTEST_SKIP() << "RVTH_TEST_SCRATCH not set";

	const std::string iso = std::string(scratch) + "/golden.iso";
	const std::string conv = "dolphin-tool convert -f iso -i \"" +
		std::string(path) + "\" -o \"" + iso + "\"";
	ASSERT_EQ(0, system(conv.c_str())) << "dolphin-tool conversion failed";

	RefFilePtr f(new RefFile(path));
	ASSERT_TRUE(f->isOpen());
	WiaReader reader(f, 0, 0);
	ASSERT_TRUE(reader.isOpen());

	FILE *golden = fopen(iso.c_str(), "rb");
	ASSERT_NE(nullptr, golden);

	// Compare in 2 MB blocks so a mismatch names the offending offset
	// instead of just saying "the images differ".
	static constexpr uint32_t kBlockLba = 4096;	// 2 MB
	std::vector<uint8_t> ours(kBlockLba * 512U);
	std::vector<uint8_t> want(kBlockLba * 512U);
	uint32_t lba = 0;
	const uint32_t total = reader.lba_len();
	while (lba < total) {
		const uint32_t n = std::min(kBlockLba, total - lba);
		ASSERT_EQ(n, reader.read(ours.data(), lba, n))
			<< "read failed at LBA " << lba
			<< " (byte offset " << (static_cast<uint64_t>(lba) * 512U)
			<< "): " << strerror(errno);
		ASSERT_EQ(n * 512U, fread(want.data(), 1, n * 512U, golden))
			<< "golden ISO short at LBA " << lba;
		if (memcmp(ours.data(), want.data(), n * 512U) != 0) {
			// Narrow the report down to the first differing byte.
			uint32_t i = 0;
			while (ours[i] == want[i]) i++;
			FAIL() << "mismatch at LBA " << lba
				<< ", byte offset "
				<< (static_cast<uint64_t>(lba) * 512U + i)
				<< " (got 0x" << std::hex << static_cast<int>(ours[i])
				<< ", want 0x" << static_cast<int>(want[i]) << std::dec << ")";
		}
		lba += n;
	}
	// The golden ISO must be exactly consumed.
	uint8_t extra;
	EXPECT_EQ(0U, fread(&extra, 1, 1, golden)) << "golden ISO longer than image";
	fclose(golden);
	unlink(iso.c_str());
}

}  // namespace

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

// Reconstructs every generated variant and compares against one shared golden
// ISO. All variants derive from the same source image, so they must all
// produce identical output. See gen_wia_matrix.sh for how RVTH_TEST_MATRIX
// gets populated, and the task report for which container/codec/block-size
// combinations dolphin-tool will actually produce.
TEST(WiaReaderTest, MatrixVariantsAllReconstructExactly)
{
	const char *dir = getenv("RVTH_TEST_MATRIX");
	if (!dir) GTEST_SKIP() << "RVTH_TEST_MATRIX not set";
	const char *path = corpusFile();
	if (!path) GTEST_SKIP() << "RVTH_TEST_RVZ not set";
	const char *scratch = getenv("RVTH_TEST_SCRATCH");
	if (!scratch) GTEST_SKIP() << "RVTH_TEST_SCRATCH not set";

	// One golden ISO from the original source, reused for every variant.
	const std::string iso = std::string(scratch) + "/matrix-golden.iso";
	const std::string conv = "dolphin-tool convert -f iso -i \"" +
		std::string(path) + "\" -o \"" + iso + "\"";
	ASSERT_EQ(0, system(conv.c_str()));

	std::string ls = std::string("ls -1 \"") + dir + "\"";
	FILE *p = popen(ls.c_str(), "r");
	ASSERT_NE(nullptr, p);
	std::vector<std::string> names;
	char line[512];
	while (fgets(line, sizeof(line), p)) {
		std::string s(line);
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
		if (!s.empty()) names.push_back(s);
	}
	pclose(p);
	ASSERT_FALSE(names.empty()) << "no variants in " << dir;

	for (const auto &name : names) {
		const std::string variant = std::string(dir) + "/" + name;
		SCOPED_TRACE(variant);

		RefFilePtr f(new RefFile(variant.c_str()));
		ASSERT_TRUE(f->isOpen());
		WiaReader reader(f, 0, 0);
		ASSERT_TRUE(reader.isOpen()) << "failed to open " << name;

		FILE *golden = fopen(iso.c_str(), "rb");
		ASSERT_NE(nullptr, golden);
		constexpr uint32_t kBlockLba = 4096;
		std::vector<uint8_t> ours(kBlockLba * 512U), want(kBlockLba * 512U);
		uint32_t lba = 0;
		const uint32_t total = reader.lba_len();
		while (lba < total) {
			const uint32_t n = std::min(kBlockLba, total - lba);
			ASSERT_EQ(n, reader.read(ours.data(), lba, n)) << "at LBA " << lba;
			ASSERT_EQ(n * 512U, fread(want.data(), 1, n * 512U, golden));
			ASSERT_EQ(0, memcmp(ours.data(), want.data(), n * 512U))
				<< "mismatch at LBA " << lba;
			lba += n;
		}
		fclose(golden);
	}
	unlink(iso.c_str());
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
