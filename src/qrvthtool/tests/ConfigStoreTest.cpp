// SPDX-License-Identifier: GPL-2.0-or-later
#include "config/ConfigStore.hpp"
#include "config/ConfigDefaults.hpp"
#include <gtest/gtest.h>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QSettings>
#include <QtCore/QTemporaryDir>

namespace {

TEST(ConfigStoreTest, FailedIoKeepsLiveValuesAndAllowsRetry)
{
	QTemporaryDir dir;
	ASSERT_TRUE(dir.isValid());
	QFile blocker(dir.path() + QStringLiteral("/blocked"));
	ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
	blocker.close();
	const QString path = blocker.fileName() + QStringLiteral("/prefs.ini");
	const QString key = QStringLiteral("language");
	ConfigStore config;
	config.set(key, QStringLiteral("fr"));
	EXPECT_NE(0, config.save(path));
	EXPECT_NE(0, config.load(path));
	EXPECT_EQ(QStringLiteral("fr"), config.get(key).toString());
	ASSERT_TRUE(blocker.remove());
	ASSERT_TRUE(QDir().mkdir(blocker.fileName()));
	ASSERT_EQ(0, config.save(path));
	QFile saved(path);
	ASSERT_TRUE(saved.open(QIODevice::ReadOnly));
	EXPECT_TRUE(saved.readAll().contains("language=fr"));
	saved.close();
	config.set(key, QStringLiteral("en"));
	ASSERT_EQ(0, config.load(path));
	EXPECT_EQ(QStringLiteral("fr"), config.get(key).toString());
}

TEST(ConfigStoreTest, BadDefaultIniIsNotPublishedOrOverwrittenAtShutdown)
{
	const QString key = QStringLiteral("lastPath");
	QFile file(ConfigStore::ConfigPath() + QLatin1String(ConfigDefaults::DefaultConfigFilename));
	const QByteArray broken("[General]\nlastPath=partial\n[broken\n");
	{
		ConfigStore config;
		config.set(key, QStringLiteral("previous"));
		ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
		ASSERT_EQ(broken.size(), file.write(broken));
		file.close();
		EXPECT_NE(0, config.load());
		EXPECT_NE(0, config.load());
		EXPECT_EQ(QStringLiteral("previous"), config.get(key).toString());
		EXPECT_NE(0, config.save());
	}
	ASSERT_TRUE(file.open(QIODevice::ReadOnly));
	EXPECT_TRUE(file.readAll() == broken);
	file.close();
	ConfigStore retry;
	EXPECT_TRUE(retry.get(key).toString().isEmpty());
	EXPECT_NE(0, retry.save());
	ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
	ASSERT_GT(file.write("[General]\nlastPath=repaired\n"), 0);
	file.close();
	ASSERT_EQ(0, retry.load());
	EXPECT_EQ(QStringLiteral("repaired"), retry.get(key).toString());
	EXPECT_EQ(0, retry.save());
}

} // anonymous namespace

int main(int argc, char **argv)
{
	::testing::InitGoogleTest(&argc, argv);
	QCoreApplication app(argc, argv);
	QTemporaryDir root;
	if (!root.isValid()) return 1;
	QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, root.path());
	QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, root.path());
	if (!ConfigStore::ConfigPath().startsWith(root.path() + QChar(L'/'))) return 1;
	return RUN_ALL_TESTS();
}
