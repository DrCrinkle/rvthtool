// SPDX-License-Identifier: GPL-2.0-or-later
#include "gtest/gtest.h"
#include "librvth/rvth_p.hpp"
#include "librvth/reader/Reader.hpp"
#include "librvth/ptbl.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <unistd.h>

namespace {
constexpr unsigned MiB = 1024 * 1024;
using Bytes = std::vector<unsigned char>;

Bytes load(const std::string &path)
{
	std::ifstream input(path, std::ios::binary);
	return Bytes(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

class TransferTest : public testing::Test {
protected:
	std::string dir, src, dst;
	Bytes image, original;
	void SetUp() override {
		const char *base = std::getenv("TMPDIR");
		dir = std::string(base ? base : ".") + "/rvth-copy-XXXXXX";
		ASSERT_TRUE(mkdtemp(&dir[0]));
		src = dir + "/input";
		dst = dir + "/output";
		image.resize(2 * MiB + 512);
		image[28] = 0xC2; image[29] = 0x33; image[30] = 0x9F; image[31] = 0x3D;
		image[MiB-1] = 42; image[MiB] = 37; image.back() = 53;
		original.assign(512, 93);
		save(src, image);
		save(dst, original);
	}
	void save(const std::string &path, const Bytes &bytes) {
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		out.close();
		ASSERT_TRUE(out.good());
	}
	void TearDown() override {
		unlink(src.c_str()); unlink(dst.c_str());
		EXPECT_EQ(0, rmdir(dir.c_str())) << "staging file leaked";
	}
};

TEST_F(TransferTest, SameFileAndHardLinkPreserveSource)
{
	RvtH input(src.c_str());
	ASSERT_TRUE(input.isOpen());
	ASSERT_EQ(0, unlink(dst.c_str()));
	ASSERT_EQ(0, link(src.c_str(), dst.c_str()));
	EXPECT_NE(0, input.extract(0, dst.c_str(), -1, 0));
	EXPECT_NE(0, input.extract(0, src.c_str(), -1, 0));
	EXPECT_TRUE(load(src) == image);
}

TEST_F(TransferTest, CancelPreservesDestinationAndRetryPublishesExactTail)
{
	RvtH input(src.c_str());
	ASSERT_TRUE(input.isOpen());
	const auto cancel = [](const RvtH_Progress_State *s, void*) { return s->lba_processed == 0; };
	EXPECT_EQ(-ECANCELED, input.extract(0, dst.c_str(), -1, 0, cancel));
	EXPECT_TRUE(load(dst) == original);
	ASSERT_EQ(0, input.extract(0, dst.c_str(), -1, 0));
	EXPECT_TRUE(load(dst) == image);
}

TEST_F(TransferTest, ShortFullBlockAndShortTailNeverPublish)
{
	for (const unsigned length : {MiB, 2 * MiB}) {
		save(src, image);
		RvtH input(src.c_str());
		ASSERT_TRUE(input.isOpen());
		ASSERT_EQ(0, truncate(src.c_str(), length));
		EXPECT_EQ(-EIO, input.extract(0, dst.c_str(), -1, 0));
		EXPECT_TRUE(load(dst) == original);
	}
}

TEST_F(TransferTest, ReusingWritableImageOverwritesOldBytesInHoles)
{
	RvtH output(dst.c_str(), static_cast<uint32_t>(image.size()/512), nullptr);
	ASSERT_TRUE(output.isOpen());
	Bytes dense(image.size(), 27);
	std::copy_n(image.begin(), 512, dense.begin());
	save(src, dense);
	{
		RvtH first(src.c_str());
		ASSERT_EQ(0, first.copyToGcm(&output, 0));
	}
	save(src, image);
	RvtH retry(src.c_str());
	ASSERT_EQ(0, retry.copyToGcm(&output, 0));
	EXPECT_TRUE(load(dst) == image);
}

TEST_F(TransferTest, FailedUpgradeDoesNotReplaceOpenStream)
{
	RefFile file(src.c_str());
	ASSERT_TRUE(file.isOpen());
	ASSERT_EQ(0, rename(dst.c_str(), src.c_str()));
	EXPECT_NE(0, file.makeWritable());
	EXPECT_FALSE(file.isWritable());
	EXPECT_EQ(static_cast<off64_t>(image.size()), file.size());
}
}

int main(int argc, char **argv)
{
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
