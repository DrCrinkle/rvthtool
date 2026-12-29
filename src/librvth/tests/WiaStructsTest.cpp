#include "librvth/reader/wia_structs.h"
#include "libwiicrypto/byteswap.h"
#include <gtest/gtest.h>
#include <cstdio>

namespace {

// Expected byte lengths of the two on-disk headers.
constexpr size_t EXPECTED_HEADER1_SIZE = 0x48;
constexpr size_t EXPECTED_HEADER2_SIZE = 0xDC;

TEST(WiaStructsTest, HeaderSizesMatchOnDiskLayout)
{
	EXPECT_EQ(EXPECTED_HEADER1_SIZE, sizeof(WiaHeader1_t));
	EXPECT_EQ(EXPECTED_HEADER2_SIZE, sizeof(WiaHeader2_t));
}

TEST(WiaStructsTest, MagicValues)
{
	// 'W','I','A',0x01 and 'R','V','Z',0x01 as big-endian u32.
	EXPECT_EQ(0x57494101U, WIA_MAGIC);
	EXPECT_EQ(0x52565A01U, RVZ_MAGIC);
}

// Reads a real corpus file and checks that the transcribed struct places
// header_2_size, disc_type, compression_type, and chunk_size where the file
// actually has them. This is the test that catches a bad transcription.
TEST(WiaStructsTest, ParsesRealCorpusFile)
{
	const char *path = getenv("RVTH_TEST_RVZ");
	if (!path) {
		GTEST_SKIP() << "RVTH_TEST_RVZ not set; skipping corpus test";
	}
	FILE *f = fopen(path, "rb");
	ASSERT_NE(nullptr, f) << "cannot open " << path;

	WiaHeader1_t h1;
	ASSERT_EQ(1U, fread(&h1, sizeof(h1), 1, f));
	EXPECT_EQ(RVZ_MAGIC, be32_to_cpu(h1.magic));
	// header_2_size is stored in header 1 and must equal our struct size.
	EXPECT_EQ(sizeof(WiaHeader2_t), be32_to_cpu(h1.header_2_size));

	WiaHeader2_t h2;
	ASSERT_EQ(1U, fread(&h2, sizeof(h2), 1, f));
	EXPECT_EQ(2U, be32_to_cpu(h2.disc_type));		// Wii
	EXPECT_EQ(WIA_CODEC_ZSTD, be32_to_cpu(h2.compression_type));
	const uint32_t chunk = be32_to_cpu(h2.chunk_size);
	EXPECT_TRUE(chunk == 131072U || chunk == 2097152U) << "chunk=" << chunk;
	// disc_header holds the raw 0x80-byte disc header; bytes 0-5 are the game ID.
	EXPECT_EQ('R', h2.disc_header[0]);

	fclose(f);
}

}  // namespace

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
	fprintf(stderr, "librvth test suite: WIA/RVZ struct layout tests.\n\n");
	fflush(nullptr);

	// coverity[fun_call_w_exception]: uncaught exceptions cause nonzero exit anyway, so don't warn.
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
