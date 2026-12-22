// SPDX-License-Identifier: GPL-2.0-or-later
// File publication tests. No device or package fixtures are needed.
#include "gtest/gtest.h"
#include "librvth/RefFile.hpp"
#include "librvth/StagedOutput.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <atomic>
#include <thread>
#ifdef _WIN32
# include <direct.h>
# include <windows.h>
#else
# include <sys/stat.h>
# include <unistd.h>
#endif

namespace {

class StagedOutputTest : public ::testing::Test
{
protected:
	std::tstring dir, source, dest, other;

	void SetUp() override
	{
#ifdef _WIN32
		TCHAR path[MAX_PATH];
		ASSERT_NE(0U, GetTempFileName(_T("."), _T("rvt"), 0, path));
		ASSERT_EQ(0, _tremove(path));
		ASSERT_EQ(0, _tmkdir(path));
#else
		char path[] = "publication-XXXXXX";
		ASSERT_NE(nullptr, mkdtemp(path));
#endif
		dir = path;
		source = dir + _T("/source");
		dest = dir + _T("/destination");
		other = dir + _T("/other");
		writeFile(source.c_str(), "input");
		writeFile(dest.c_str(), "original");
	}

	void TearDown() override
	{
		if (dir.empty()) return;
		_tremove(source.c_str());
		_tremove(dest.c_str());
		_tremove(other.c_str());
#ifdef _WIN32
		EXPECT_EQ(0, _trmdir(dir.c_str()));
#else
		EXPECT_EQ(0, rmdir(dir.c_str()));
#endif
	}

	static void writeFile(const TCHAR *path, const char *bytes)
	{
		FILE *f = _tfopen(path, _T("wb"));
		ASSERT_NE(nullptr, f);
		EXPECT_EQ(strlen(bytes), fwrite(bytes, 1, strlen(bytes), f));
		EXPECT_EQ(0, fclose(f));
	}

	static void writeStage(StagedOutput &out, const char *bytes)
	{
		FILE *f = out.releaseStream();
		ASSERT_NE(nullptr, f);
		EXPECT_EQ(strlen(bytes), fwrite(bytes, 1, strlen(bytes), f));
		EXPECT_EQ(0, StagedOutput::finish(f));
	}

	static std::string contents(const std::tstring &path)
	{
		FILE *f = _tfopen(path.c_str(), _T("rb"));
		if (!f) return {};
		char buf[128];
		const size_t size = fread(buf, 1, sizeof(buf), f);
		EXPECT_EQ(0, fclose(f));
		return std::string(buf, size);
	}
};

TEST_F(StagedOutputTest, abandonedOutputLeavesPriorBytes)
{
	{
		StagedOutput out;
		ASSERT_EQ(0, out.begin(source.c_str(), dest.c_str()));
		RefFile file(out.path(), out.releaseStream());
		ASSERT_TRUE(file.isOpen());
		ASSERT_EQ(4U, file.write("part", 1, 4));
	}
	EXPECT_EQ("original", contents(dest));
}

TEST_F(StagedOutputTest, rejectsAliasesAndSpecialFiles)
{
	StagedOutput out;
	EXPECT_LT(out.begin(source.c_str(), source.c_str()), 0);
	EXPECT_LT(out.begin(source.c_str(), dir.c_str()), 0);
#ifdef _WIN32
	ASSERT_TRUE(CreateHardLink(other.c_str(), source.c_str(), nullptr));
#else
	ASSERT_EQ(0, link(source.c_str(), other.c_str()));
#endif
	EXPECT_LT(out.begin(source.c_str(), other.c_str()), 0);
	StagedOutput aliases[2];
	ASSERT_EQ(0, aliases[0].begin(nullptr, source.c_str()));
	ASSERT_EQ(0, aliases[1].begin(nullptr, other.c_str()));
	writeStage(aliases[0], "one");
	writeStage(aliases[1], "two");
	EXPECT_LT(StagedOutput::commitSet(aliases, 2), 0);
	EXPECT_EQ("input", contents(other));
#ifndef _WIN32
	ASSERT_EQ(0, unlink(other.c_str()));
	ASSERT_EQ(0, symlink("destination", other.c_str()));
	EXPECT_LT(out.begin(source.c_str(), other.c_str()), 0);
	ASSERT_EQ(0, unlink(other.c_str()));
	ASSERT_EQ(0, mkfifo(other.c_str(), 0600));
	EXPECT_LT(out.begin(source.c_str(), other.c_str()), 0);
#endif
	EXPECT_EQ("input", contents(source));
	EXPECT_EQ("original", contents(dest));
}

#ifndef _WIN32
TEST_F(StagedOutputTest, lateWriteFailureLeavesOriginal)
{
	StagedOutput out;
	ASSERT_EQ(0, out.begin(source.c_str(), dest.c_str()));
	FILE *f = out.releaseStream();
	char buffer[1024];
	ASSERT_EQ(0, setvbuf(f, buffer, _IOFBF, sizeof(buffer)));
	ASSERT_NE(EOF, fputc('X', f));
	// The buffered write succeeded; the first real write at flush must fail.
	FILE *readOnly = fopen(source.c_str(), "rb");
	ASSERT_NE(nullptr, readOnly);
	ASSERT_GE(dup2(fileno(readOnly), fileno(f)), 0);
	EXPECT_LT(StagedOutput::finish(f), 0);
	EXPECT_EQ(0, fclose(readOnly));
	EXPECT_EQ("original", contents(dest));
}

TEST_F(StagedOutputTest, neverPublishesOrDeletesAnotherWritersFile)
{
	std::tstring stage;
	{
		StagedOutput out;
		ASSERT_EQ(0, out.begin(source.c_str(), dest.c_str()));
		stage = out.path();
		writeStage(out, "discard");
		ASSERT_EQ(0, rename(stage.c_str(), other.c_str()));
		writeFile(stage.c_str(), "another writer");
		EXPECT_LT(out.commit(), 0);
	}
	EXPECT_EQ("another writer", contents(stage));
	EXPECT_EQ(0, unlink(stage.c_str()));
	EXPECT_EQ("original", contents(dest));
}
#endif

TEST_F(StagedOutputTest, staleWriterCannotReplaceNewerFile)
{
	StagedOutput slow, fast;
	ASSERT_EQ(0, slow.begin(source.c_str(), dest.c_str()));
	ASSERT_EQ(0, fast.begin(source.c_str(), dest.c_str()));
	writeStage(slow, "stale");
	writeStage(fast, "winner");
	ASSERT_EQ(0, fast.commit());
	EXPECT_LT(slow.commit(), 0);
	EXPECT_EQ("winner", contents(dest));
}

TEST_F(StagedOutputTest, simultaneousCommitsHaveOneWinner)
{
	StagedOutput a, b;
	ASSERT_EQ(0, a.begin(source.c_str(), dest.c_str()));
	ASSERT_EQ(0, b.begin(source.c_str(), dest.c_str()));
	writeStage(a, "first");
	writeStage(b, "second");
	std::atomic<bool> ready{false}, start{false};
	int result = 0;
	std::thread writer([&]() {
		ready = true;
		while (!start) std::this_thread::yield();
		result = b.commit();
	});
	while (!ready) std::this_thread::yield();
	start = true;
	const int mine = a.commit();
	writer.join();
	ASSERT_NE(mine == 0, result == 0);
	EXPECT_EQ(mine == 0 ? "first" : "second", contents(dest));
}

TEST_F(StagedOutputTest, failedLastPublicationRollsBackAndAllowsRetry)
{
	for (bool fail : {true, false}) {
		StagedOutput files[3];
		ASSERT_EQ(0, files[0].begin(nullptr, source.c_str()));
		ASSERT_EQ(0, files[1].begin(nullptr, other.c_str()));
		ASSERT_EQ(0, files[2].begin(nullptr, dest.c_str()));
		writeStage(files[0], "first");
		writeStage(files[1], "second");
		writeStage(files[2], "third");
		if (fail) {
			ASSERT_EQ(0, _tremove(files[2].path()));
			EXPECT_LT(StagedOutput::commitSet(files, 3), 0);
			EXPECT_EQ("input", contents(source));
			EXPECT_EQ("original", contents(dest));
			EXPECT_EQ(-1, _tremove(other.c_str()));
			EXPECT_EQ(ENOENT, errno);
		} else {
			EXPECT_EQ(0, StagedOutput::commitSet(files, 3));
			EXPECT_EQ("first", contents(source));
			EXPECT_EQ("second", contents(other));
			EXPECT_EQ("third", contents(dest));
		}
	}
}

} // anonymous namespace

int RVTH_CDECL main(int argc, char *argv[])
{
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
