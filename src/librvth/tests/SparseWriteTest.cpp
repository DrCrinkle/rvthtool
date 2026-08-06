/***************************************************************************
 * RVT-H Tool (librvth/tests)                                              *
 * SparseWriteTest.cpp: Sparse write coalescing test.                      *
 *                                                                         *
 * Copyright (c) 2018-2025 by David Korth.                                 *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

// Google Test
#include "gtest/gtest.h"

// librvth
// NOTE: RvtHPrivate::findNextSparseRun() is the sparse-run scanner used by
// RvtH::copyToGcm() to coalesce sparse writes.
#include "librvth/rvth_p.hpp"

// C includes. (C++ namespace)
#include <cstdint>
#include <cstring>

// C++ includes.
#include <vector>
using std::vector;

namespace LibRvtH { namespace Tests {

// Buffer size used by RvtH::copyToGcm().
static constexpr unsigned int BUF_SIZE = 1U * 1024U * 1024U;

/**
 * Deterministic PRNG.
 * Used instead of rand() so the generated patterns are identical
 * on all platforms and C libraries.
 */
class Random
{
public:
	explicit Random(uint32_t seed) : m_state(seed ? seed : 1) { }

	uint32_t next(void)
	{
		// xorshift32
		uint32_t x = m_state;
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		m_state = x;
		return x;
	}

private:
	uint32_t m_state;
};

/**
 * Simulated destination disc image.
 * Records both the written data and which LBAs were touched, so a
 * change in sparseness is detected as well as a change in contents.
 */
class FakeImage
{
public:
	explicit FakeImage(unsigned int lba_count)
		: m_data(static_cast<size_t>(lba_count) * LBA_SIZE, 0)
		, m_written(lba_count, false)
		, m_writeCount(0)
	{ }

	void write(uint32_t lba_start, uint32_t lba_len, const uint8_t *src)
	{
		ASSERT_LE(static_cast<size_t>(lba_start) + lba_len, m_written.size());
		memcpy(&m_data[static_cast<size_t>(lba_start) * LBA_SIZE],
		       src, static_cast<size_t>(lba_len) * LBA_SIZE);
		for (uint32_t i = 0; i < lba_len; i++) {
			m_written[lba_start + i] = true;
		}
		m_writeCount++;
	}

	const vector<uint8_t> &data(void) const { return m_data; }
	const vector<bool> &written(void) const { return m_written; }
	unsigned int writeCount(void) const { return m_writeCount; }

private:
	vector<uint8_t> m_data;		// Image contents
	vector<bool> m_written;		// Per-LBA "was written" flags
	unsigned int m_writeCount;	// Number of write() calls
};

/**
 * Reference implementation: the original per-block sparse write loop,
 * as it existed before write coalescing was added to RvtH::copyToGcm().
 * @return Final lba_nonsparse value.
 */
static uint32_t writeSparse_perBlock(FakeImage *image, const uint8_t *buf,
	unsigned int buf_size, unsigned int block_size, uint32_t lba_count)
{
	const uint32_t lba_per_block = block_size / LBA_SIZE;
	uint32_t lba_nonsparse = 0;

	for (unsigned int sprs = 0; sprs < buf_size; sprs += block_size) {
		if (!RvtHPrivate::isBlockEmpty(&buf[sprs], block_size)) {
			// Block is not empty.
			lba_nonsparse = lba_count + (sprs / LBA_SIZE);
			image->write(lba_nonsparse, lba_per_block, &buf[sprs]);
			lba_nonsparse += (lba_per_block - 1);
		}
	}

	return lba_nonsparse;
}

/**
 * Coalesced implementation: exactly what RvtH::copyToGcm() does now,
 * driven by RvtHPrivate::findNextSparseRun().
 * @return Final lba_nonsparse value.
 */
static uint32_t writeSparse_coalesced(FakeImage *image, const uint8_t *buf,
	unsigned int buf_size, unsigned int block_size, uint32_t lba_count)
{
	uint32_t lba_nonsparse = 0;
	unsigned int run_start, run_size;

	for (unsigned int sprs = 0;
	     RvtHPrivate::findNextSparseRun(buf, buf_size, block_size, sprs, &run_start, &run_size);
	     sprs = run_start + run_size)
	{
		const uint32_t lba_run = lba_count + (run_start / LBA_SIZE);
		const uint32_t lba_run_len = run_size / LBA_SIZE;
		image->write(lba_run, lba_run_len, &buf[run_start]);
		lba_nonsparse = lba_run + lba_run_len - 1;
	}

	return lba_nonsparse;
}

/** findNextSparseRun() unit tests **/

class FindNextSparseRunTest : public ::testing::Test
{
protected:
	void SetUp(void) final
	{
		m_buf.assign(BUF_SIZE, 0);
	}

	/**
	 * Mark a range of blocks as non-empty.
	 * @param first_block	[in] First block index.
	 * @param count		[in] Number of blocks.
	 */
	void fillBlocks(unsigned int first_block, unsigned int count)
	{
		memset(&m_buf[first_block * 4096], 0xA5, count * 4096);
	}

	vector<uint8_t> m_buf;
};

/**
 * An all-empty buffer has no runs.
 */
TEST_F(FindNextSparseRunTest, allEmpty)
{
	unsigned int run_start = 12345, run_size = 12345;
	EXPECT_FALSE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096, 0,
		&run_start, &run_size));
}

/**
 * An all-non-empty buffer is a single run spanning the whole buffer.
 */
TEST_F(FindNextSparseRunTest, allFull)
{
	fillBlocks(0, BUF_SIZE / 4096);

	unsigned int run_start = 0, run_size = 0;
	ASSERT_TRUE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096, 0,
		&run_start, &run_size));
	EXPECT_EQ(0U, run_start);
	EXPECT_EQ(BUF_SIZE, run_size);

	// No further runs.
	EXPECT_FALSE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096,
		run_start + run_size, &run_start, &run_size));
}

/**
 * A single non-empty block in the middle is a one-block run.
 */
TEST_F(FindNextSparseRunTest, singleBlock)
{
	fillBlocks(5, 1);

	unsigned int run_start = 0, run_size = 0;
	ASSERT_TRUE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096, 0,
		&run_start, &run_size));
	EXPECT_EQ(5U * 4096U, run_start);
	EXPECT_EQ(4096U, run_size);

	EXPECT_FALSE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096,
		run_start + run_size, &run_start, &run_size));
}

/**
 * Adjacent non-empty blocks are coalesced into one run;
 * blocks separated by an empty block are not.
 */
TEST_F(FindNextSparseRunTest, coalescesAdjacentOnly)
{
	fillBlocks(2, 3);	// blocks 2,3,4 -> one run
	fillBlocks(9, 1);	// block 9      -> separate run

	unsigned int run_start = 0, run_size = 0;
	ASSERT_TRUE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096, 0,
		&run_start, &run_size));
	EXPECT_EQ(2U * 4096U, run_start);
	EXPECT_EQ(3U * 4096U, run_size);

	ASSERT_TRUE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096,
		run_start + run_size, &run_start, &run_size));
	EXPECT_EQ(9U * 4096U, run_start);
	EXPECT_EQ(4096U, run_size);

	EXPECT_FALSE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096,
		run_start + run_size, &run_start, &run_size));
}

/**
 * A run that ends at the end of the buffer is not dropped.
 * This is the case the original sentinel-free loop had to handle explicitly.
 */
TEST_F(FindNextSparseRunTest, runAtEndOfBuffer)
{
	const unsigned int last_block = (BUF_SIZE / 4096) - 1;
	fillBlocks(last_block, 1);

	unsigned int run_start = 0, run_size = 0;
	ASSERT_TRUE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 4096, 0,
		&run_start, &run_size));
	EXPECT_EQ(last_block * 4096U, run_start);
	EXPECT_EQ(4096U, run_size);
}

/**
 * The scanner works at 512-byte granularity as well.
 * RvtH::copyToGcm() uses this for the trailing partial buffer.
 */
TEST_F(FindNextSparseRunTest, blockSize512)
{
	memset(&m_buf[512], 0xA5, 512 * 2);	// LBAs 1,2

	unsigned int run_start = 0, run_size = 0;
	ASSERT_TRUE(RvtHPrivate::findNextSparseRun(m_buf.data(), BUF_SIZE, 512, 0,
		&run_start, &run_size));
	EXPECT_EQ(512U, run_start);
	EXPECT_EQ(1024U, run_size);
}

/** Differential test: coalesced writes must match per-block writes exactly **/

class SparseWriteEquivalenceTest : public ::testing::TestWithParam<unsigned int>
{ };

/**
 * For a randomly generated sparse pattern at a given block density, the
 * coalesced write path must produce byte-for-byte identical image contents,
 * an identical set of written LBAs (i.e. identical sparseness), and an
 * identical final lba_nonsparse value compared to the original per-block path.
 */
TEST_P(SparseWriteEquivalenceTest, matchesPerBlockWrites)
{
	const unsigned int density = GetParam();	// 0-10, blocks in 10 non-empty
	static constexpr unsigned int TRIAL_COUNT = 50;
	static constexpr unsigned int BLOCK_SIZE = 4096;
	const unsigned int block_count = BUF_SIZE / BLOCK_SIZE;

	Random rng(0x52565448 + density);	// 'RVTH' + density
	vector<uint8_t> buf(BUF_SIZE);

	for (unsigned int trial = 0; trial < TRIAL_COUNT; trial++) {
		// Generate a sparse pattern at the requested density.
		memset(buf.data(), 0, BUF_SIZE);
		for (unsigned int blk = 0; blk < block_count; blk++) {
			if ((rng.next() % 10) >= density) {
				continue;
			}
			// Fill the block with non-zero bytes.
			uint8_t *const p = &buf[blk * BLOCK_SIZE];
			for (unsigned int i = 0; i < BLOCK_SIZE; i++) {
				p[i] = static_cast<uint8_t>(rng.next() | 1);
			}
		}

		// Vary the destination offset between trials.
		const uint32_t lba_count = (trial % 7) * (BUF_SIZE / LBA_SIZE);
		const unsigned int image_lbas = lba_count + (BUF_SIZE / LBA_SIZE);

		FakeImage imgOrig(image_lbas), imgNew(image_lbas);
		const uint32_t nsOrig = writeSparse_perBlock(
			&imgOrig, buf.data(), BUF_SIZE, BLOCK_SIZE, lba_count);
		const uint32_t nsNew = writeSparse_coalesced(
			&imgNew, buf.data(), BUF_SIZE, BLOCK_SIZE, lba_count);

		// Image contents must be identical.
		EXPECT_EQ(imgOrig.data(), imgNew.data())
			<< "density=" << density << " trial=" << trial
			<< ": image contents differ";
		// Sparseness must be identical: the same LBAs, and only those,
		// may be written. Otherwise the resulting file is not sparse
		// in the same places.
		EXPECT_EQ(imgOrig.written(), imgNew.written())
			<< "density=" << density << " trial=" << trial
			<< ": set of written LBAs differs (sparseness changed)";
		// lba_nonsparse decides whether copyToGcm() writes a trailing
		// zero block to set the final file size.
		EXPECT_EQ(nsOrig, nsNew)
			<< "density=" << density << " trial=" << trial
			<< ": lba_nonsparse differs";

		// Coalescing must never issue more writes than the per-block path.
		EXPECT_LE(imgNew.writeCount(), imgOrig.writeCount())
			<< "density=" << density << " trial=" << trial
			<< ": coalescing increased the write count";
	}
}

INSTANTIATE_TEST_CASE_P(sparseWriteEquivalence, SparseWriteEquivalenceTest,
	::testing::Values(0, 1, 2, 3, 5, 7, 9, 10));

/**
 * Fully-dense data, e.g. an encrypted Wii partition, is the common case:
 * the entire buffer must collapse into a single write() call.
 */
TEST(SparseWriteCoalescingTest, denseBufferIsOneWrite)
{
	vector<uint8_t> buf(BUF_SIZE, 0xA5);
	const unsigned int image_lbas = BUF_SIZE / LBA_SIZE;

	FakeImage imgOrig(image_lbas), imgNew(image_lbas);
	writeSparse_perBlock(&imgOrig, buf.data(), BUF_SIZE, 4096, 0);
	writeSparse_coalesced(&imgNew, buf.data(), BUF_SIZE, 4096, 0);

	EXPECT_EQ(BUF_SIZE / 4096, imgOrig.writeCount());
	EXPECT_EQ(1U, imgNew.writeCount());
	EXPECT_EQ(imgOrig.data(), imgNew.data());
	EXPECT_EQ(imgOrig.written(), imgNew.written());
}

} }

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
	fprintf(stderr, "librvth test suite: Sparse write coalescing tests.\n\n");
	fflush(nullptr);

	// coverity[fun_call_w_exception]: uncaught exceptions cause nonzero exit anyway, so don't warn.
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
