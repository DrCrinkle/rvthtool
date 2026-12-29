// SPDX-License-Identifier: GPL-2.0-or-later
#include "config/ConfigStore.hpp"
#include "windows/SelectDeviceDialog.hpp"
#include <gtest/gtest.h>
#include <QApplication>
#include <QListWidget>
#include <QTemporaryDir>
#include <cstdlib>
#include <cstring>

// Supply a snapshot and hotplug events at the public query boundary. No drives
// are enumerated. Dispatch still goes through the dialog's real queued callback.
struct _RvtH_ListenForDevices {
	RvtH_DeviceCallback callback;
	void *userdata;
};
static RvtH_ListenForDevices listener;
static const char path[] = "/dev/test-reader";

extern "C" RvtH_ListenForDevices *rvth_listen_for_devices(RvtH_DeviceCallback callback, void *userdata)
{
	listener = {callback, userdata};
	return &listener;
}

extern "C" void rvth_listener_stop(RvtH_ListenForDevices *)
{
	listener = {};
}

extern "C" RvtH_QueryEntry *rvth_query_devices(int *err)
{
	*err = 0;
	auto *entry = static_cast<RvtH_QueryEntry *>(calloc(1, sizeof(RvtH_QueryEntry)));
	entry->device_name = strdup(path);
	entry->usb_serial = strdup("100000001");
	entry->size = 4096;
	return entry;
}

extern "C" TCHAR *rvth_get_device_serial_number(const TCHAR *, int *)
{
	return nullptr;
}

static void hotplug(RvtH_Listen_State_e state, const char *serial = nullptr)
{
	RvtH_QueryEntry entry{};
	entry.device_name = path;
	entry.usb_serial = serial;
	entry.size = serial ? 8192 : 0;
	listener.callback(&listener, &entry, state, listener.userdata);
}

TEST(ListenerDialogTest, QueuedAddOverRefreshThenRemoveLeavesNoPhantom)
{
	ConfigStore config;
	SelectDeviceDialog dialog(&config);
	auto *list = dialog.findChild<QListWidget *>();
	ASSERT_NE(nullptr, list);
	ASSERT_NE(nullptr, listener.callback);
	hotplug(RVTH_LISTEN_CONNECTED, "100000001");
	ASSERT_TRUE(QMetaObject::invokeMethod(&dialog, "refresh"));
	QCoreApplication::processEvents();
	EXPECT_EQ(1, list->count());
	hotplug(RVTH_LISTEN_DISCONNECTED);
	QCoreApplication::processEvents();
	EXPECT_EQ(0, list->count());
}

TEST(ListenerDialogTest, ReusedNodeUpdatesMetadataButNotAcceptedResult)
{
	ConfigStore config;
	SelectDeviceDialog dialog(&config);
	auto *list = dialog.findChild<QListWidget *>();
	ASSERT_NE(nullptr, list);
	ASSERT_NE(nullptr, listener.callback);
	list->setCurrentRow(0);
	hotplug(RVTH_LISTEN_CONNECTED, "200000002");
	QCoreApplication::processEvents();
	EXPECT_EQ(-1, list->currentRow());
	list->setCurrentRow(0);
	ASSERT_TRUE(QMetaObject::invokeMethod(&dialog, "accept"));
	EXPECT_EQ(QStringLiteral("200000002"), dialog.serialNumber());
	EXPECT_EQ(8192, dialog.hddSize());
	// The main window may process queued events before deleting the dialog.
	hotplug(RVTH_LISTEN_CONNECTED, "100000003");
	QCoreApplication::processEvents();
	EXPECT_EQ(QStringLiteral("200000002"), dialog.serialNumber());
}

int main(int argc, char **argv)
{
	::testing::InitGoogleTest(&argc, argv);
	QTemporaryDir config;
	if (!config.isValid() || !qputenv("XDG_CONFIG_HOME", config.path().toUtf8()))
		return 1;
	QApplication app(argc, argv);
	return RUN_ALL_TESTS();
}
