// SPDX-License-Identifier: GPL-2.0-or-later
// Reopen sparse RVT-H images after an NHCD entry has been cleared.
#include "gtest/gtest.h"
#include "librvth/rvth.hpp"
#include "librvth/rvth_error.h"
#include "libwiicrypto/byteswap.h"

#include <cstdlib>
#include <unistd.h>

namespace {

class BankRecoveryTest : public ::testing::Test
{
protected:
	char path[32] = "BankRecovery-XXXXXX";
	int fd = -1;
	NHCD_BankTable table = {};
	static constexpr uint32_t start = NHCD_BANK_START_LBA(0, NHCD_BANK_COUNT);
	static constexpr uint32_t partition = 0x50000 / LBA_SIZE;
	static constexpr uint32_t data = 0x20000 / LBA_SIZE;

	template<typename T>
	void put(uint32_t lba, const T &value)
	{
		ASSERT_EQ(static_cast<ssize_t>(sizeof(value)),
			pwrite(fd, &value, sizeof(value), LBA_TO_BYTES(lba)));
	}

	void SetUp() final
	{
		fd = mkstemp(path);
		ASSERT_GE(fd, 0);
		ASSERT_EQ(0, ftruncate(fd, LBA_TO_BYTES(start + NHCD_BANK_COUNT * NHCD_BANK_SIZE_LBA)));
		table.header.magic = cpu_to_be32(NHCD_BANKTABLE_MAGIC);
		table.header.bank_count = cpu_to_be32(NHCD_BANK_COUNT);
		put(NHCD_BANKTABLE_ADDRESS_LBA, table);
		GCN_DiscHeader header = {};
		header.magic_wii = cpu_to_be32(WII_MAGIC);
		put(start, header);
	}

	void TearDown() final
	{
		if (fd >= 0) {
			close(fd);
			unlink(path);
		}
	}

	void setPartitionEnd(uint32_t end)
	{
		struct {
			RVL_VolumeGroupTable groups;
			RVL_PartitionTableEntry game;
		} pt = {};
		pt.groups.vg[0].count = cpu_to_be32(1);
		pt.groups.vg[0].addr = cpu_to_be32((RVL_VolumeGroupTable_ADDRESS + sizeof(pt.groups)) / 4);
		pt.game.addr = cpu_to_be32(partition * (LBA_SIZE / 4));
		put(start + BYTES_TO_LBA(RVL_VolumeGroupTable_ADDRESS), pt);
		RVL_PartitionHeader header = {};
		header.data_offset = cpu_to_be32(data * (LBA_SIZE / 4));
		header.data_size = cpu_to_be32((end - partition - data) * (LBA_SIZE / 4));
		put(start + partition, header);
	}
};

TEST_F(BankRecoveryTest, clearedRowPreservesEvidenceOfSecondLayer)
{
	constexpr uint32_t occupied = NHCD_BANK_SIZE_LBA + 128;
	setPartitionEnd(occupied);
	table.entries[0].type = cpu_to_be32(NHCD_BankType_Wii_DL);
	table.entries[0].lba_start = cpu_to_be32(start);
	table.entries[0].lba_len = cpu_to_be32(NHCD_BANK_WII_DL_SIZE_RETAIL_LBA);
	put(NHCD_BANKTABLE_ADDRESS_LBA, table);
	{
		RvtH indexed(path);
		ASSERT_TRUE(indexed.isOpen());
		ASSERT_EQ(NHCD_BANK_COUNT, indexed.bankCount());
		EXPECT_FALSE(indexed.bankEntry(0)->extent_unknown);
		EXPECT_EQ(NHCD_BANK_WII_DL_SIZE_RETAIL_LBA, indexed.bankEntry(0)->lba_len);
		EXPECT_EQ(RVTH_BankType_Wii_DL_Bank2, indexed.bankEntry(1)->type);
	}

	table.entries[0] = {};
	put(NHCD_BANKTABLE_ADDRESS_LBA, table);
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	ASSERT_EQ(NHCD_BANK_COUNT, reopened.bankCount());
	const auto *entry = reopened.bankEntry(0);
	ASSERT_TRUE(entry->is_deleted);
	EXPECT_EQ(RVTH_BankType_Wii_DL, entry->type);
	EXPECT_TRUE(entry->extent_unknown);
	EXPECT_EQ(occupied, entry->lba_len);
	EXPECT_EQ(RVTH_BankType_Wii_DL_Bank2, reopened.bankEntry(1)->type);
	EXPECT_EQ(start + NHCD_BANK_SIZE_LBA, reopened.bankEntry(1)->lba_start);
}

TEST_F(BankRecoveryTest, indexedImageWithReconstructedHeaderStillOwnsBothSlots)
{
	setPartitionEnd(NHCD_BANK_SIZE_LBA + 128);
	table.entries[0].type = cpu_to_be32(NHCD_BankType_Wii_DL);
	table.entries[0].lba_start = cpu_to_be32(start);
	table.entries[0].lba_len = cpu_to_be32(NHCD_BANK_WII_DL_SIZE_NOCRYPTO_LBA);
	put(NHCD_BANKTABLE_ADDRESS_LBA, table);
	GCN_DiscHeader header = {};
	put(start, header);
	header.magic_wii = cpu_to_be32(WII_MAGIC);
	put(start + partition + data, header);
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	ASSERT_EQ(NHCD_BANK_COUNT, reopened.bankCount());
	const auto *entry = reopened.bankEntry(0);
	EXPECT_EQ(RVTH_BankType_Wii_DL, entry->type);
	EXPECT_EQ(NHCD_BANK_WII_DL_SIZE_NOCRYPTO_LBA, entry->lba_len);
	EXPECT_FALSE(entry->is_deleted);
	EXPECT_FALSE(entry->extent_unknown);
	EXPECT_EQ(RVTH_BankType_Wii_DL_Bank2, reopened.bankEntry(1)->type);
}

TEST_F(BankRecoveryTest, secondVolumeGroupCanEstablishMinimum)
{
	setPartitionEnd(4096);
	struct {
		RVL_VolumeGroupTable groups;
		RVL_PartitionTableEntry game;
		RVL_PartitionTableEntry channel;
	} pt = {};
	pt.groups.vg[0].count = pt.groups.vg[1].count = cpu_to_be32(1);
	pt.groups.vg[0].addr = cpu_to_be32(0x40020 / 4);
	pt.groups.vg[1].addr = cpu_to_be32(0x40028 / 4);
	pt.game.addr = cpu_to_be32(partition * (LBA_SIZE / 4));
	pt.channel.addr = cpu_to_be32(4096 * (LBA_SIZE / 4));
	pt.channel.type = cpu_to_be32(2);
	put(start + BYTES_TO_LBA(RVL_VolumeGroupTable_ADDRESS), pt);
	RVL_PartitionHeader header = {};
	header.data_offset = cpu_to_be32(data * (LBA_SIZE / 4));
	header.data_size = cpu_to_be32((NHCD_BANK_SIZE_LBA - 4096) * (LBA_SIZE / 4));
	put(start + 4096, header);
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	ASSERT_EQ(NHCD_BANK_COUNT, reopened.bankCount());
	EXPECT_EQ(NHCD_BANK_SIZE_LBA + data, reopened.bankEntry(0)->lba_len);
	EXPECT_TRUE(reopened.bankEntry(0)->extent_unknown);
	EXPECT_EQ(RVTH_BankType_Wii_DL_Bank2, reopened.bankEntry(1)->type);
}

TEST_F(BankRecoveryTest, missingPartitionSizeIsNotSingleLayerCapacity)
{
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	ASSERT_EQ(NHCD_BANK_COUNT, reopened.bankCount());
	const auto *entry = reopened.bankEntry(0);
	ASSERT_TRUE(entry->is_deleted);
	EXPECT_TRUE(entry->extent_unknown);
	EXPECT_EQ(0U, entry->lba_len);
	EXPECT_EQ(RVTH_ERROR_BANK_UNKNOWN, reopened.verifyWiiPartitions(0));
}

TEST_F(BankRecoveryTest, smallPartitionDoesNotProveSingleLayer)
{
	setPartitionEnd(4096);
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	const auto *entry = reopened.bankEntry(0);
	ASSERT_NE(nullptr, entry);
	EXPECT_TRUE(entry->extent_unknown);
	EXPECT_EQ(4096U, entry->lba_len);
}

TEST_F(BankRecoveryTest, invalidPartitionSizeDoesNotClaimSecondLayer)
{
	setPartitionEnd(2 * NHCD_BANK_SIZE_LBA + 128);
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	const auto *entry = reopened.bankEntry(0);
	ASSERT_NE(nullptr, entry);
	EXPECT_TRUE(entry->extent_unknown);
	EXPECT_EQ(0U, entry->lba_len);
	EXPECT_NE(RVTH_BankType_Wii_DL, entry->type);
}

TEST_F(BankRecoveryTest, inferredSecondLayerNeverHidesActiveNeighbor)
{
	setPartitionEnd(NHCD_BANK_SIZE_LBA + 128);
	table.entries[1].type = cpu_to_be32(NHCD_BankType_GCN);
	table.entries[1].lba_start = cpu_to_be32(start + NHCD_BANK_SIZE_LBA);
	table.entries[1].lba_len = cpu_to_be32(NHCD_BANK_GCN_SIZE_NR_LBA);
	put(NHCD_BANKTABLE_ADDRESS_LBA, table);
	GCN_DiscHeader header = {};
	header.magic_gcn = cpu_to_be32(GCN_MAGIC);
	put(start + NHCD_BANK_SIZE_LBA, header);
	RvtH reopened(path);
	ASSERT_TRUE(reopened.isOpen());
	ASSERT_EQ(NHCD_BANK_COUNT, reopened.bankCount());
	EXPECT_TRUE(reopened.bankEntry(0)->extent_unknown);
	EXPECT_NE(RVTH_BankType_Wii_DL, reopened.bankEntry(0)->type);
	EXPECT_EQ(RVTH_BankType_GCN, reopened.bankEntry(1)->type);
	EXPECT_FALSE(reopened.bankEntry(1)->is_deleted);
	EXPECT_FALSE(reopened.bankEntry(1)->extent_unknown);
}

} // namespace

int main(int argc, char **argv)
{
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
