#include <managers/eventLoop/EventLoopManager.hpp>

#include <gtest/gtest.h>
#include <fcntl.h>
#include <memory>
#include <sys/eventfd.h>

TEST(ScopedDeferred, CancelsOnOriginatingLoop) {
    const std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> LOOP{wl_event_loop_create(), wl_event_loop_destroy};
    ASSERT_TRUE(LOOP);
    bool                called = false;
    UP<SScopedDeferred> survivor;
    {
        CEventLoopManager manager{nullptr, LOOP.get()};
        auto              handle = manager.deferScoped([&] { called = true; });
        handle.reset();
        wl_event_loop_dispatch_idle(LOOP.get());
        EXPECT_FALSE(called);
        survivor = manager.deferScoped([&] { called = true; });
    }
    survivor.reset();
    wl_event_loop_dispatch_idle(LOOP.get());
    EXPECT_FALSE(called);
}

TEST(ScopedReadableWait, AlreadyReadableFdStillDispatchesLater) {
    const std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> LOOP{wl_event_loop_create(), wl_event_loop_destroy};
    ASSERT_TRUE(LOOP);
    CEventLoopManager manager{nullptr, LOOP.get()};
    int               calls = 0;

    const auto        WAITER = manager.waitReadableScoped(Hyprutils::OS::CFileDescriptor{eventfd(1, EFD_CLOEXEC)}, [&] { ++calls; });
    ASSERT_TRUE(WAITER);
    EXPECT_TRUE(WAITER->isReadable());
    EXPECT_EQ(calls, 0);

    ASSERT_EQ(wl_event_loop_dispatch(LOOP.get(), 0), 0);
    ASSERT_EQ(wl_event_loop_dispatch(LOOP.get(), 0), 0);
    EXPECT_EQ(calls, 1);
}

TEST(ScopedReadableWait, ResetUnregistersAndClosesFd) {
    const std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> LOOP{wl_event_loop_create(), wl_event_loop_destroy};
    ASSERT_TRUE(LOOP);
    CEventLoopManager manager{nullptr, LOOP.get()};
    bool              called = false;

    const int         FD     = eventfd(1, EFD_CLOEXEC);
    auto              waiter = manager.waitReadableScoped(Hyprutils::OS::CFileDescriptor{FD}, [&] { called = true; });
    ASSERT_TRUE(waiter);
    waiter.reset();

    EXPECT_EQ(fcntl(FD, F_GETFD), -1);
    ASSERT_EQ(wl_event_loop_dispatch(LOOP.get(), 0), 0);
    EXPECT_FALSE(called);
}
