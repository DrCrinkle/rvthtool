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

// A writable scratch stream exercises the same private copy and NHCD writer
// without a device or a production option to enable disk-image mutation.
TEST_F(TransferTest, CancelThenRetryDiscardsOldCacheOnlyOnceCopyStarts)
{
	RvtH input(src.c_str());
	ASSERT_TRUE(input.isOpen());
	RvtHPrivate disk(nullptr);
	disk.file = std::make_shared<RefFile>(dst.c_str(), true);
	disk.imageType = RVTH_ImageType_HDD_Image;
	disk.nhcdStatus = NHCD_STATUS_OK;
	disk.entries.resize(8);
	auto &slot = disk.entries[0];
	slot.lba_start = NHCD_BANK_START_LBA(0, 8);
	slot.type = RVTH_BankType_Wii_SL;
	slot.is_deleted = true;
	slot.pt_count = 1;
	slot.ptbl = static_cast<pt_entry_t *>(calloc(1, sizeof(pt_entry_t)));
	const auto early = [](const RvtH_Progress_State*, void*) { return false; };
	EXPECT_EQ(-ECANCELED, disk.importBank(&input, 0, 0, early, nullptr, nullptr));
	EXPECT_TRUE(slot.is_deleted);
	EXPECT_EQ(RVTH_BankType_Wii_SL, slot.type);
	EXPECT_EQ(0, disk.file->size());
	const auto mid = [](const RvtH_Progress_State *s, void*) { return s->lba_processed == 0; };
	EXPECT_EQ(-ECANCELED, disk.importBank(&input, 0, 0, mid, nullptr, nullptr));
	EXPECT_EQ(RVTH_BankType_Empty, slot.type);
	EXPECT_EQ(nullptr, slot.ptbl);
	EXPECT_EQ(0U, slot.pt_count);
	unsigned char row[4] = {};
	const off64_t table = LBA_TO_BYTES(NHCD_BANKTABLE_ADDRESS_LBA + 1);
	ASSERT_EQ(4U, disk.file->seekoAndRead(table, SEEK_SET, row, 1, 4));
	EXPECT_EQ(0, row[0]);
	ASSERT_EQ(0, disk.importBank(&input, 0, 0, nullptr, nullptr, nullptr));
	EXPECT_EQ(RVTH_BankType_GCN, slot.type);
	EXPECT_FALSE(slot.is_deleted);
	EXPECT_EQ(nullptr, slot.ptbl);
	ASSERT_EQ(4U, disk.file->seekoAndRead(table, SEEK_SET, row, 1, 4));
	EXPECT_EQ(0, memcmp(row, "GC1L", 4));
	Bytes actual(image.size());
	ASSERT_EQ(actual.size(), disk.file->seekoAndRead(LBA_TO_BYTES(slot.lba_start), SEEK_SET,
		actual.data(), 1, actual.size()));
	EXPECT_TRUE(actual == image);
}

TEST_F(TransferTest, ReplacingDeletedDualLayerReleasesItsOwnSecondSlot)
{
	RvtH input(src.c_str());
	RvtHPrivate disk(nullptr);
	disk.file = std::make_shared<RefFile>(dst.c_str(), true);
	disk.imageType = RVTH_ImageType_HDD_Image;
	disk.nhcdStatus = NHCD_STATUS_OK;
	disk.entries.resize(8);
	auto &head = disk.entries[0];
	head.lba_start = NHCD_BANK_START_LBA(0, 8);
	head.type = RVTH_BankType_Wii_DL;
	head.is_deleted = true;
	head.extent_unknown = true;
	disk.entries[1].type = RVTH_BankType_Wii_DL_Bank2;
	ASSERT_NE(0, disk.importBank(&input, 1, 0, nullptr, nullptr, nullptr));
	ASSERT_EQ(0, disk.importBank(&input, 0, 0, nullptr, nullptr, nullptr));
	EXPECT_EQ(RVTH_BankType_Empty, disk.entries[1].type);
	EXPECT_EQ(NHCD_BANK_START_LBA(1, 8), disk.entries[1].lba_start);
}

TEST_F(TransferTest, FailedFinalizationLeavesIndexUnpublished)
{
	// A readable Wii header without usable partition metadata cannot be finalized.
	image[24] = 0x5D; image[25] = 0x1C; image[26] = 0x9E; image[27] = 0xA3;
	save(src, image);
	RvtH input(src.c_str());
	ASSERT_TRUE(input.isOpen());
	RvtHPrivate disk(nullptr);
	disk.file = std::make_shared<RefFile>(dst.c_str(), true);
	disk.imageType = RVTH_ImageType_HDD_Image;
	disk.nhcdStatus = NHCD_STATUS_OK;
	disk.entries.resize(8);
	disk.entries[0].lba_start = NHCD_BANK_START_LBA(0, 8);
	const int ios = -1;
	EXPECT_NE(0, disk.importBank(&input, 0, 0, nullptr, nullptr, &ios));
	EXPECT_EQ(RVTH_BankType_Empty, disk.entries[0].type);
	if (disk.file->size() > 0) {
		unsigned char row[4] = {};
		ASSERT_EQ(4U, disk.file->seekoAndRead(LBA_TO_BYTES(NHCD_BANKTABLE_ADDRESS_LBA + 1), SEEK_SET, row, 1, 4));
		EXPECT_EQ(0, row[0]);
	}
}

TEST_F(TransferTest, InterruptedImportDoesNotIndexIncompleteData)
{
	RvtH input(src.c_str());
	ASSERT_TRUE(input.isOpen());
	RvtHPrivate disk(nullptr);
	disk.file = std::make_shared<RefFile>(dst.c_str(), true);
	disk.imageType = RVTH_ImageType_HDD_Image;
	disk.nhcdStatus = NHCD_STATUS_OK;
	disk.entries.resize(8);
	disk.entries[0].lba_start = NHCD_BANK_START_LBA(0, 8);
	ASSERT_EQ(0, truncate(src.c_str(), MiB));
	EXPECT_EQ(-EIO, disk.importBank(&input, 0, 0, nullptr, nullptr, nullptr));
	EXPECT_EQ(RVTH_BankType_Empty, disk.entries[0].type);
	unsigned char row[4] = {};
	ASSERT_EQ(4U, disk.file->seekoAndRead(LBA_TO_BYTES(NHCD_BANKTABLE_ADDRESS_LBA + 1), SEEK_SET, row, 1, 4));
	EXPECT_EQ(0, row[0]);
}

TEST_F(TransferTest, InterruptedGameCubeCannotReopenAsRecoverable)
{
	RvtH input(src.c_str());
	{
		RvtHPrivate disk(nullptr);
		disk.file = std::make_shared<RefFile>(dst.c_str(), true);
		disk.imageType = RVTH_ImageType_HDD_Image;
		disk.nhcdStatus = NHCD_STATUS_OK;
		disk.entries.resize(8);
		disk.entries[0].lba_start = NHCD_BANK_START_LBA(0, 8);
		const unsigned char nhcd[12] = {'N','H','C','D',0,0,0,1,0,0,0,8};
		ASSERT_EQ(0, disk.file->seeko(LBA_TO_BYTES(NHCD_BANKTABLE_ADDRESS_LBA), SEEK_SET));
		ASSERT_EQ(sizeof(nhcd), disk.file->write(nhcd, 1, sizeof(nhcd)));
		ASSERT_EQ(0, disk.file->flush());
		ASSERT_EQ(0, truncate(dst.c_str(), LBA_TO_BYTES(NHCD_BANK_START_LBA(8, 8))));
		const auto cancel = [](const RvtH_Progress_State *s, void*) { return !s->lba_processed; };
		ASSERT_EQ(-ECANCELED, disk.importBank(&input, 0, 0, cancel, nullptr, nullptr));
	}
	RvtH reopened(dst.c_str());
	ASSERT_EQ(8U, reopened.bankCount());
	EXPECT_FALSE(reopened.bankEntry(0)->is_deleted);
	EXPECT_NE(RVTH_BankType_GCN, reopened.bankEntry(0)->type);
}

#ifdef RVTH_WRAP_FSYNC
extern "C" int __real_fsync(int);
static bool failNextSync;
extern "C" int __wrap_fsync(int fd)
{
	if (!failNextSync) return __real_fsync(fd);
	failNextSync = false;
	errno = EIO;
	return -1;
}

TEST_F(TransferTest, IndexSyncFailureQuarantinesPossiblyRestoredBank)
{
	RvtHPrivate disk(nullptr);
	disk.file = std::make_shared<RefFile>(dst.c_str(), true);
	disk.imageType = RVTH_ImageType_HDD_Image;
	disk.nhcdStatus = NHCD_STATUS_OK;
	disk.entries.resize(8);
	auto &slot = disk.entries[0];
	slot.type = RVTH_BankType_GCN;
	slot.is_deleted = true;
	slot.lba_start = NHCD_BANK_START_LBA(0, 8);
	slot.lba_len = NHCD_BANK_GCN_SIZE_NR_LBA;
	auto restored = slot;
	restored.is_deleted = false;
	failNextSync = true;
	ASSERT_EQ(-EIO, disk.writeBankEntry(0, nullptr, &restored));
	EXPECT_FALSE(slot.is_deleted);
	EXPECT_EQ(RVTH_BankType_Unknown, slot.type);
	RvtH input(src.c_str());
	EXPECT_NE(0, disk.importBank(&input, 0, 0, nullptr, nullptr, nullptr));
}
#endif

TEST_F(TransferTest, ProgressCannotStartASecondWriter)
{
	RvtH input(src.c_str());
	RvtHPrivate disk(nullptr);
	disk.file = std::make_shared<RefFile>(dst.c_str(), true);
	disk.imageType = RVTH_ImageType_HDD_Image;
	disk.nhcdStatus = NHCD_STATUS_OK;
	disk.entries.resize(8);
	disk.entries[0].lba_start = NHCD_BANK_START_LBA(0, 8);
	struct Context { RvtHPrivate *disk; RvtH *input; int result; } ctx{&disk, &input, 0};
	const auto nested = [](const RvtH_Progress_State*, void *data) {
		auto &c = *static_cast<Context*>(data);
		c.result = c.disk->importBank(c.input, 0, 0, nullptr, nullptr, nullptr);
		return false;
	};
	EXPECT_EQ(-ECANCELED, disk.importBank(&input, 0, 0, nested, &ctx, nullptr));
	EXPECT_EQ(-EBUSY, ctx.result);
	EXPECT_EQ(0, disk.file->size());
	EXPECT_EQ(0, disk.importBank(&input, 0, 0, nullptr, nullptr, nullptr));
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
