/***************************************************************************
 * RVT-H Tool (qrvthtool)                                                  *
 * WorkerObjectTest.cpp: Job cancellation, retry and bank publication.     *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "gtest/gtest.h"
#include "WorkerObject.hpp"
#include "RvtHModel.hpp"
#include "RvtHSortFilterProxyModel.hpp"
#include "widgets/BankEntryView.hpp"
#include <QtWidgets/QLabel>
#include "libwiicrypto/byteswap.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtWidgets/QApplication>

#include <cerrno>

namespace {

enum class Cancel { BeforeStart, DuringCopy, Never };

void runJob(QThread &thread, RvtH &image, const QString &filename, WorkerObject::Operation operation, Cancel cancel)
{
	QEventLoop loop;
	auto *worker = new WorkerObject;
	worker->setRvtH(&image);
	worker->setBank(0);
	worker->setGcmFilename(filename);
	bool cancelled = false;
	bool destroyed = false;
	int completions = 0;
	int updates = 0;
	int last = -1;
	QElapsedTimer duration;
	QObject::connect(worker, &WorkerObject::destroyed, [&]() {
		destroyed = (QThread::currentThread() == &thread);
	});
	// Stop at a real progress checkpoint until the GUI thread responds.
	QObject::connect(worker, &WorkerObject::updateStatus, &loop,
		[&](const QString &, int value, int maximum) {
			if (updates == 0) {
				EXPECT_EQ(0, value);
			} else {
				EXPECT_GT(value, last);
				// Never skip more than 5% plus a single 1 MiB copy chunk.
				EXPECT_LE(value - last, maximum / 20 + 1048576 / LBA_SIZE);
			}
			last = value;
			++updates;
			if (cancel == Cancel::DuringCopy && value > 0 && value < maximum) {
				worker->cancel();
				cancelled = true;
			}
		}, Qt::BlockingQueuedConnection);
	QObject::connect(worker, &WorkerObject::finished, &loop, [&](const QString &, int err) {
		++completions;
		EXPECT_EQ(cancel == Cancel::Never ? 0 : -ECANCELED, err);
		thread.quit();
	});
	QObject::connect(&thread, &QThread::finished, &loop, &QEventLoop::quit);
	if (cancel == Cancel::BeforeStart) {
		worker->cancel();
	}
	duration.start();
	worker->start(&thread, operation);
	loop.exec();
	thread.wait();
	EXPECT_TRUE(destroyed);
	EXPECT_EQ(1, completions);
	EXPECT_EQ(cancel == Cancel::BeforeStart, updates == 0);
	EXPECT_EQ(cancel == Cancel::DuringCopy, cancelled);
	if (cancel == Cancel::Never) {
		EXPECT_EQ(image.bankEntry(0)->lba_len, static_cast<unsigned int>(last));
		// Limit redundant notifications, not the speed of the test machine.
		// Start + 20 milestones, plus a possible heartbeat every 100 ms.
		EXPECT_LE(updates, 21 + duration.elapsed() / 100);
	}
}

void exerciseExtraction(int sizeMiB)
{
	QTemporaryDir dir;
	ASSERT_TRUE(dir.isValid());
	QFile source(dir.path() + QStringLiteral("/source.gcm"));
	ASSERT_TRUE(source.open(QIODevice::WriteOnly));
	GCN_DiscHeader header = {};
	header.magic_gcn = cpu_to_be32(GCN_MAGIC);
	ASSERT_EQ(sizeof(header), source.write(reinterpret_cast<const char*>(&header), sizeof(header)));
	ASSERT_TRUE(source.resize(sizeMiB * 1024 * 1024));
	source.close();
#ifdef _WIN32
	RvtH image(reinterpret_cast<const wchar_t*>(source.fileName().utf16()));
#else
	RvtH image(source.fileName().toUtf8().constData());
#endif
	ASSERT_TRUE(image.isOpen());
	QFile output(dir.path() + QStringLiteral("/destination.gcm"));
	QThread thread;
	using Operation = WorkerObject::Operation;
	runJob(thread, image, output.fileName(), Operation::Import, Cancel::BeforeStart);
	runJob(thread, image, output.fileName(), Operation::Extract, Cancel::BeforeStart);
	EXPECT_FALSE(output.exists());
	runJob(thread, image, output.fileName(), Operation::Extract, Cancel::DuringCopy);
	EXPECT_FALSE(output.exists());
	runJob(thread, image, output.fileName(), Operation::Extract, Cancel::Never);
	ASSERT_TRUE(output.open(QIODevice::ReadOnly));
	ASSERT_TRUE(source.open(QIODevice::ReadOnly));
	ASSERT_EQ(source.size(), output.size());
	for (int i = 0; i < sizeMiB; i++) {
		const QByteArray expected = source.read(1024 * 1024);
		ASSERT_EQ(1024 * 1024, expected.size());
		ASSERT_TRUE(output.read(expected.size()) == expected);
	}
}

TEST(WorkerObjectTest, CancellationAndFreshRetry)
{
	exerciseExtraction(2);
}

TEST(WorkerObjectTest, CoalesceBurstWithoutLosingIntermediateOrTerminalProgress)
{
	exerciseExtraction(64);
}

TEST(WorkerObjectTest, UncertainDeletedBankHasNoAssumedSizeOrLayerCount)
{
	RvtH_BankEntry entry = {};
	entry.type = RVTH_BankType_Wii_SL;
	entry.is_deleted = true;
	entry.extent_unknown = true;
	BankEntryView view;
	view.setBankEntry(&entry);
	auto *type = view.findChild<QLabel*>(QStringLiteral("lblType"));
	auto *size = view.findChild<QLabel*>(QStringLiteral("lblSize"));
	ASSERT_NE(nullptr, type);
	ASSERT_NE(nullptr, size);
	EXPECT_FALSE(type->text().contains(QStringLiteral("Single-Layer")));
	EXPECT_EQ(QStringLiteral("Unknown"), size->text());
}

#ifndef _WIN32
TEST(WorkerObjectTest, OnlyPublishBothRowsAtRefresh)
{
	// Sparse, regular image. Simulate metadata changes without device writes.
	QTemporaryDir dir;
	ASSERT_TRUE(dir.isValid());
	QFile source(dir.path() + QStringLiteral("/banks.img"));
	ASSERT_TRUE(source.open(QIODevice::WriteOnly));
	ASSERT_TRUE(source.resize(LBA_TO_BYTES(NHCD_BANK_START_LBA(8, 8))));
	ASSERT_TRUE(source.seek(LBA_TO_BYTES(NHCD_BANKTABLE_ADDRESS_LBA)));
	NHCD_BankTable_Header header = {};
	header.magic = cpu_to_be32(NHCD_BANKTABLE_MAGIC);
	header.bank_count = cpu_to_be32(8);
	ASSERT_EQ(sizeof(header), source.write(reinterpret_cast<const char*>(&header), sizeof(header)));
	source.close();
	RvtH image(source.fileName().toUtf8().constData());
	ASSERT_EQ(8U, image.bankCount());
	RvtHModel model;
	model.setRvtH(&image);
	RvtHSortFilterProxyModel proxy;
	proxy.setSourceModel(&model);
	ASSERT_EQ(8, proxy.rowCount());
	const RvtH_BankEntry *const detail = model.bankEntry(0);
	ASSERT_NE(nullptr, detail);
	EXPECT_EQ(nullptr, detail->reader);
	auto *first = const_cast<RvtH_BankEntry*>(image.bankEntry(0));
	auto *second = const_cast<RvtH_BankEntry*>(image.bankEntry(1));
	first->type = RVTH_BankType_Wii_DL;
	second->type = RVTH_BankType_Wii_DL_Bank2;
	EXPECT_EQ(RVTH_BankType_Empty, detail->type);
	EXPECT_EQ(QStringLiteral("1"), model.index(0, 0).data().toString());
	EXPECT_EQ(QStringLiteral("2"), model.index(1, 0).data().toString());
	model.forceBankUpdate(0);
	EXPECT_EQ(RVTH_BankType_Wii_DL, detail->type);
	EXPECT_EQ(QStringLiteral("1\n2"), proxy.index(0, 0).data().toString());
	EXPECT_EQ(7, proxy.rowCount());
	first->type = second->type = RVTH_BankType_Empty;
	EXPECT_FALSE(model.index(1, 0).data().isValid());
	model.forceBankUpdate(0);
	EXPECT_EQ(8, proxy.rowCount());
	EXPECT_EQ(QStringLiteral("2"), proxy.index(1, 0).data().toString());
}
#endif

} // anonymous namespace

int main(int argc, char **argv)
{
	::testing::InitGoogleTest(&argc, argv);
	QApplication app(argc, argv);
	return RUN_ALL_TESTS();
}
