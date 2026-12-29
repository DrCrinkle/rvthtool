/***************************************************************************
 * RVT-H Tool (librvth/tests)                                              *
 * MappedReaderTest.cpp: CISO and WBFS logical reads.                      *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "librvth/reader/Reader.hpp"
#include "librvth/nhcd_structs.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include <unistd.h>

namespace {

class MappedReaderTest : public ::testing::Test
{
protected:
	void openImage(const std::vector<uint8_t> &image)
	{
		char path[] = "mapped-reader-XXXXXX";
		const int fd = mkstemp(path);
		ASSERT_GE(fd, 0);
		RefFilePtr file(new RefFile(path));
		const int removed = unlink(path);
		const ssize_t written = write(fd, image.data(), image.size());
		ASSERT_EQ(0, close(fd));
		ASSERT_EQ(0, removed);
		ASSERT_EQ(static_cast<ssize_t>(image.size()), written);
		ASSERT_TRUE(file->isOpen());
		reader.reset(Reader::open(file, 0, 0));
		ASSERT_NE(nullptr, reader);
		ASSERT_TRUE(reader->isOpen());
	}

	void expectSpan(uint32_t start, const std::vector<uint8_t> &expected)
	{
		const uint32_t count = BYTES_TO_LBA(expected.size());
		std::vector<uint8_t> actual(expected.size(), 0xAA);
		ASSERT_EQ(count, reader->read(actual.data(), start, count));
		if (memcmp(actual.data(), expected.data(), expected.size()) != 0) {
			const auto diff = std::mismatch(expected.begin(), expected.end(), actual.begin());
			EXPECT_EQ(*diff.first, *diff.second) << "at byte " << diff.first - expected.begin();
		}
	}

	std::unique_ptr<Reader> reader;
};

constexpr uint32_t cisoBlock = 32768;
constexpr uint32_t wbfsBlock = 2 * 1024 * 1024;

TEST_F(MappedReaderTest, CisoHoleIsDistinctFromPhysicalBlock255)
{
	// 32 KiB header, then 256 allocated blocks. Only logical block 1 is a hole.
	std::vector<uint8_t> image(257 * cisoBlock);
	memcpy(image.data(), "CISO", 4);
	image[5] = 0x80;	// Little-endian 0x8000.
	std::fill_n(image.begin() + 8, 257, 1);
	image[8 + 1] = 0;
	std::fill_n(image.begin() + 2 * cisoBlock - LBA_SIZE, LBA_SIZE, 0x11);
	std::fill_n(image.begin() + 2 * cisoBlock, cisoBlock, 0x22);
	std::fill_n(image.begin() + 3 * cisoBlock, LBA_SIZE, 0x33);
	std::fill_n(image.begin() + 256 * cisoBlock, cisoBlock, 0xFF);
	ASSERT_NO_FATAL_FAILURE(openImage(image));
	ASSERT_EQ(257U * 64, reader->lba_len());

	// Last sector of 0, hole, all of 2, first sector of 3.
	std::vector<uint8_t> expected(130 * LBA_SIZE);
	std::fill_n(expected.begin(), LBA_SIZE, 0x11);
	std::fill_n(expected.begin() + 65 * LBA_SIZE, cisoBlock, 0x22);
	std::fill_n(expected.end() - LBA_SIZE, LBA_SIZE, 0x33);
	expectSpan(63, expected);
	expectSpan(reader->lba_len() - 1, std::vector<uint8_t>(LBA_SIZE, 0xFF));
}

TEST_F(MappedReaderTest, WbfsSplitsHolesAndReorderedBlocks)
{
	std::vector<uint8_t> image(5 * wbfsBlock);
	memcpy(image.data(), "WBFS", 4);
	image[6] = 0x50;	// 0x5000 512-byte sectors, big-endian.
	image[8] = 9;
	image[9] = 21;
	image[12] = 1;	// First disc present.
	const uint8_t map[] = {0,2, 0,0, 0,3, 0,4, 0,1};
	memcpy(image.data() + LBA_SIZE + 0x100, map, sizeof(map));
	for (int i = 1; i <= 4; ++i) {
		std::fill_n(image.begin() + i * wbfsBlock, wbfsBlock, 0x10 * i);
	}
	ASSERT_NO_FATAL_FAILURE(openImage(image));
	ASSERT_EQ(5U * 4096, reader->lba_len());

	// A partial first block, a hole, a contiguous pair, then a backward jump.
	std::vector<uint8_t> expected(3 * wbfsBlock + 2 * LBA_SIZE);
	std::fill_n(expected.begin(), LBA_SIZE, 0x20);
	std::fill_n(expected.begin() + LBA_SIZE + wbfsBlock, wbfsBlock, 0x30);
	std::fill_n(expected.begin() + LBA_SIZE + 2 * wbfsBlock, wbfsBlock, 0x40);
	std::fill_n(expected.end() - LBA_SIZE, LBA_SIZE, 0x10);
	expectSpan(4095, expected);

	uint8_t buf[LBA_SIZE]{};
	errno = 0;
	EXPECT_EQ(0U, reader->read(buf, UINT32_MAX, 1));
	EXPECT_EQ(EIO, errno);
}

TEST_F(MappedReaderTest, ShortReadFailsAndNextRequestRepositions)
{
	std::vector<uint8_t> image(cisoBlock + LBA_SIZE + 1, 0);
	memcpy(image.data(), "CISO", 4);
	image[5] = 0x80;
	image[8] = 1;
	image[cisoBlock] = 0x42;
	ASSERT_NO_FATAL_FAILURE(openImage(image));
	uint8_t buf[2 * LBA_SIZE]{};
	errno = EDOM;	// A previous operation's error must not escape on EOF.
	EXPECT_EQ(0U, reader->read(buf, 0, 2));
	EXPECT_EQ(EIO, errno);
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(1U, reader->read(buf, 0, 1));
	EXPECT_EQ(0x42, buf[0]);
}

} // namespace

int main(int argc, char *argv[])
{
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
