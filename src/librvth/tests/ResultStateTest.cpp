/***************************************************************************
 * RVT-H Tool (librvth/tests)                                              *
 * ResultStateTest.cpp: Reader, bank selection and verification outcomes.   *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "librvth/rvth.hpp"
#include "librvth/rvth_error.h"
#include "librvth/nhcd_structs.h"
#include "rvthtool/verify.h"
#include <gtest/gtest.h>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

namespace {

class ResultStateTest : public ::testing::Test
{
protected:
	char path[32] = "result-state-XXXXXX";
	int fd = -1;

	void SetUp() final
	{
		fd = mkstemp(path);
		ASSERT_GE(fd, 0);
	}

	void TearDown() final
	{
		if (fd >= 0) {
			close(fd);
			EXPECT_EQ(0, unlink(path));
		}
	}

	void writeImage(const std::vector<uint8_t> &bytes)
	{
		ASSERT_EQ(static_cast<ssize_t>(bytes.size()), write(fd, bytes.data(), bytes.size()));
	}

	void expectClosed()
	{
		int err = 0;
		RvtH image(path, &err);
		EXPECT_NE(0, err);
		EXPECT_FALSE(image.isOpen());
		EXPECT_EQ(0U, image.bankCount());
		EXPECT_EQ(RVTH_ImageType_Unknown, image.imageType());
	}
};

TEST_F(ResultStateTest, FailedContainerInitializationDoesNotPublishABank)
{
	std::vector<uint8_t> bytes(4096);
	memcpy(bytes.data(), "RVZ\x01", 4);
	ASSERT_NO_FATAL_FAILURE(writeImage(bytes));
	expectClosed();
	EXPECT_EXIT(execl(RVTHTOOL_EXE, "rvthtool", "verify", path, (char*)nullptr),
		::testing::ExitedWithCode(EXIT_FAILURE), "ERROR opening");
}

TEST_F(ResultStateTest, PartialSectorIsNotAHeader)
{
	ASSERT_NO_FATAL_FAILURE(writeImage(std::vector<uint8_t>(LBA_SIZE - 1)));
	expectClosed();
}

TEST_F(ResultStateTest, MissingMappedHeaderFailsAfterReaderInitialization)
{
	// The CISO map declares a first logical block but its data is absent.
	std::vector<uint8_t> bytes(32768);
	memcpy(bytes.data(), "CISO", 4);
	bytes[5] = 0x80;
	bytes[8] = 1;
	ASSERT_NO_FATAL_FAILURE(writeImage(bytes));
	expectClosed();
}

TEST_F(ResultStateTest, DeleteCommandsRequireBothOperandsAfterOptions)
{
	ASSERT_NO_FATAL_FAILURE(writeImage(std::vector<uint8_t>(LBA_SIZE)));
	for (const char *cmd : {"delete", "undelete"}) {
		EXPECT_EXIT(execl(RVTHTOOL_EXE, "rvthtool", "-N", cmd, path, (char*)nullptr),
			::testing::ExitedWithCode(EXIT_FAILURE), "missing parameters");
	}
}

TEST_F(ResultStateTest, InvalidBankDoesNotDispatch)
{
	ASSERT_NO_FATAL_FAILURE(writeImage(std::vector<uint8_t>(LBA_SIZE)));
	for (const char *cmd : {"delete", "undelete", "verify", "import", "extract"}) {
		// Extract/import require a second filename. The image itself is disposable.
		const char *extra = (strcmp(cmd, "import") == 0 || strcmp(cmd, "extract") == 0) ? path : nullptr;
		EXPECT_EXIT(execl(RVTHTOOL_EXE, "rvthtool", cmd, path, "2", extra, (char*)nullptr),
			::testing::ExitedWithCode(EXIT_FAILURE), "Invalid bank number");
	}
	for (const char *bank : {"0", "", "1x", "4294967297", "-18446744073709551615"}) {
		EXPECT_EXIT(execl(RVTHTOOL_EXE, "rvthtool", "--", "verify", path, bank, (char*)nullptr),
			::testing::ExitedWithCode(EXIT_FAILURE), "Invalid bank number");
	}
}

} // namespace

int main(int argc, char *argv[])
{
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
