// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real listener thread and poll loop without a physical device.
#include "librvth/query.h"
#include <gtest/gtest.h>
#include <libudev.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <future>
#include <cstring>
#include <string>
#include <vector>

// Substitute only the udev event source. Each byte represents one event.
struct udev_monitor {
	int events[2];
};
struct udev_device {
	char event;
};
static udev_monitor monitor;
static bool failEnable;
static std::atomic<int> openMonitors{0};
static std::atomic<int> releasedEvents{0};

extern "C" udev_monitor *udev_monitor_new_from_netlink(udev *, const char *)
{
	if (pipe(monitor.events) < 0)
		return nullptr;
	++openMonitors;
	return &monitor;
}

extern "C" udev_monitor *udev_monitor_unref(udev_monitor *mon)
{
	close(mon->events[0]);
	close(mon->events[1]);
	--openMonitors;
	return nullptr;
}

extern "C" int udev_monitor_filter_add_match_subsystem_devtype(udev_monitor *, const char *, const char *)
{
	return 0;
}

extern "C" int udev_monitor_enable_receiving(udev_monitor *mon)
{
	// Queue an ignored event and a disconnect before the thread even starts.
	// No later device activity will wake it when the owner asks it to stop.
	return !failEnable && write(mon->events[1], "?-", 2) == 2 ? 0 : -EIO;
}

extern "C" int udev_monitor_get_fd(udev_monitor *mon)
{
	return mon->events[0];
}

extern "C" udev_device *udev_monitor_receive_device(udev_monitor *mon)
{
	char event;
	return read(mon->events[0], &event, 1) == 1 ? new udev_device{event} : nullptr;
}

extern "C" const char *udev_device_get_action(udev_device *dev)
{
	return dev->event == '-' ? "remove" : nullptr;
}

extern "C" const char *udev_device_get_devnode(udev_device *dev)
{
	switch (dev->event) {
		case 'A': return "/dev/test-A";
		case 'B': return "/dev/test-B";
		case 'C': return "/dev/test-C";
		default: return "/dev/test-reader";
	}
}

struct udev_list_entry { const char *name; };
static udev_list_entry matches[] = {{"A"}, {"B"}, {"C"}};
extern "C" int udev_enumerate_scan_devices(udev_enumerate *) { return 0; }
extern "C" udev_list_entry *udev_enumerate_get_list_entry(udev_enumerate *) { return matches; }
extern "C" udev_list_entry *udev_list_entry_get_next(udev_list_entry *item)
{
	return item == &matches[2] ? nullptr : item + 1;
}
extern "C" const char *udev_list_entry_get_name(udev_list_entry *item) { return item->name; }
extern "C" udev_device *udev_device_new_from_syspath(udev *, const char *name)
{
	return new udev_device{*name};
}
extern "C" udev_device *udev_device_get_parent_with_subsystem_devtype(udev_device *dev, const char *, const char *)
{
	return dev;
}
extern "C" const char *udev_device_get_sysattr_value(udev_device *, const char *key)
{
	if (!strcmp(key, "idVendor")) return "057e";
	if (!strcmp(key, "idProduct")) return "0304";
	if (!strcmp(key, "serial")) return "10000001";
	return nullptr;
}

TEST(ListenerTest, EnumerationRetainsAllThreeMatchesInOrder)
{
	int err = 0;
	auto *list = rvth_query_devices(&err);
	EXPECT_EQ(0, err);
	std::vector<std::string> nodes;
	for (auto *p = list; p; p = p->next) nodes.emplace_back(p->device_name);
	rvth_query_free(list);
	EXPECT_EQ((std::vector<std::string>{"/dev/test-A", "/dev/test-B", "/dev/test-C"}), nodes);
}

extern "C" udev_device *udev_device_unref(udev_device *dev)
{
	delete dev;
	++releasedEvents;
	return nullptr;
}

struct Notification {
	std::promise<void> entered;
	std::promise<RvtH_ListenForDevices *> exited;
	bool selfStop;
};

static void notify(RvtH_ListenForDevices *listener, const RvtH_QueryEntry *entry,
	RvtH_Listen_State_e state, void *userdata)
{
	auto &notice = *static_cast<Notification *>(userdata);
	EXPECT_EQ(RVTH_LISTEN_DISCONNECTED, state);
	EXPECT_STREQ("/dev/test-reader", entry->device_name);
	if (notice.selfStop)
		rvth_listener_stop(listener);
	notice.exited.set_value_at_thread_exit(listener);
	notice.entered.set_value();
}

TEST(ListenerTest, FailedSetupIsNotAWorkingListener)
{
	failEnable = true;
	auto *listener = rvth_listen_for_devices(notify, nullptr);
	failEnable = false;
	EXPECT_EQ(nullptr, listener);
	if (listener)
		rvth_listener_stop(listener);
	EXPECT_EQ(0, openMonitors.load());
}

TEST(ListenerTest, StopJoinsAndReleasesEventsBeforeRetry)
{
	using namespace std::chrono;
	for (bool selfStop : {false, true}) {
		Notification notice;
		notice.selfStop = selfStop;
		auto entered = notice.entered.get_future();
		auto exited = notice.exited.get_future();
		releasedEvents = 0;
		auto *listener = rvth_listen_for_devices(notify, &notice);
		ASSERT_NE(nullptr, listener);
		// The fake monitor queues both events during enable, before dispatch.
		EXPECT_EQ(std::future_status::ready, entered.wait_for(seconds(2)));
		rvth_listener_stop(listener);
		EXPECT_EQ(std::future_status::ready, exited.wait_for(seconds(0)));
		ASSERT_EQ(std::future_status::ready, exited.wait_for(seconds(2)));
		EXPECT_EQ(listener, exited.get());
		EXPECT_EQ(2, releasedEvents.load());
		EXPECT_EQ(0, openMonitors.load());
	}
}

int main(int argc, char **argv)
{
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
