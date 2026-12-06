/*
 * Copyright (C) 2014 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */


#define BOOST_TEST_MODULE tst-wait-for

#include <boost/test/unit_test.hpp>
#include <osv/elf.hh>
#include <osv/sched.hh>
#include <osv/waitqueue.hh>
#include <osv/clock.hh>
#include <cstdlib>

using namespace osv::clock::literals;

BOOST_AUTO_TEST_CASE(test_wait_for_one_timer)
{
    auto now = osv::clock::uptime::now();
    sched::timer tmr(*sched::thread::current());
    tmr.set(now + 1_s);
    sched::thread::wait_for(tmr);
    auto later = osv::clock::uptime::now();
    BOOST_REQUIRE(std::abs(later - (now + 1_s)) < 20_ms);
    BOOST_REQUIRE(tmr.expired());
}

BOOST_AUTO_TEST_CASE(test_wait_for_two_timers)
{
    auto now = osv::clock::uptime::now();
    sched::timer tmr1(*sched::thread::current());
    sched::timer tmr2(*sched::thread::current());
    tmr1.set(now + 2_s);
    tmr2.set(now + 1_s);
    sched::thread::wait_for(tmr1, tmr2);
    BOOST_REQUIRE(!tmr1.expired() && tmr2.expired());
    tmr2.cancel();
    sched::thread::wait_for(tmr1, tmr2);
    BOOST_REQUIRE(tmr1.expired() && !tmr2.expired());
}

BOOST_AUTO_TEST_CASE(test_waitqueue_1)
{
    waitqueue wq;
    mutex mtx;
    int counter = 0;
    WITH_LOCK(mtx) {
        std::unique_ptr<sched::thread> waker(sched::thread::make([&] {
            WITH_LOCK(mtx) {
                ++counter;
                wq.wake_one(mtx);
            }
        }));
        waker->start();
        wq.wait(mtx);
        waker->join();
    }
    BOOST_REQUIRE(counter == 1);
}

BOOST_AUTO_TEST_CASE(test_waitqueue_2)
{
    waitqueue wq;
    mutex mtx;
    int counter = 0;
    sched::timer tmr(*sched::thread::current());
    WITH_LOCK(mtx) {
        tmr.set(500_ms);
        std::unique_ptr<sched::thread> waker(sched::thread::make([&] {
            sched::thread::sleep(1_s);
            WITH_LOCK(mtx) {
                ++counter;
                wq.wake_one(mtx);
            }
        }));
        waker->start();
        // timer wait
        sched::thread::wait_for(mtx, wq, tmr);
        BOOST_REQUIRE(tmr.expired());
        BOOST_REQUIRE(counter == 0);
        // null wait
        sched::thread::wait_for(mtx, wq, tmr);
        BOOST_REQUIRE(tmr.expired());
        BOOST_REQUIRE(counter == 0);
        // wait for wq
        tmr.cancel();
        sched::thread::wait_for(mtx, wq, tmr);
        BOOST_REQUIRE(counter == 1);
        waker->join();
    }
}

BOOST_AUTO_TEST_CASE(test_wait_for_predicate)
{
    std::atomic<bool> x = { false };
    auto sleeper = sched::thread::current();
    std::unique_ptr<sched::thread> waker(sched::thread::make([&] {
        sched::thread::sleep(1_s);
        x.store(true);
        sleeper->wake();
    }));
    waker->start();
    // send some spurious wakeups for fun
    std::unique_ptr<sched::thread> false_waker(sched::thread::make([&] {
        for (auto i = 0; i < 100; ++i) {
            sched::thread::sleep(100_ms);
            sleeper->wake();
        }
    }));
    sched::timer tmr(*sched::thread::current());
    tmr.set(500_ms);
    sched::thread::wait_for(tmr, [&] { return x.load(); });
    BOOST_REQUIRE(tmr.expired());
    BOOST_REQUIRE(!x.load());
    tmr.cancel();
    sched::thread::wait_for(tmr, [&] { return x.load(); });
    BOOST_REQUIRE(!tmr.expired());
    BOOST_REQUIRE(x.load());
    waker->join();
    false_waker->join();
}

BOOST_AUTO_TEST_CASE(test_waitqueue_linked_list_1)
{
    waitqueue wq;
    mutex mtx;
    sched::wait_object<waitqueue> wo(wq, &mtx);
    wo.arm();
    BOOST_REQUIRE(!wq.empty());
    wo.disarm();
    BOOST_REQUIRE(wq.empty());
}

BOOST_AUTO_TEST_CASE(test_waitqueue_linked_list_2)
{
    waitqueue wq;
    mutex mtx;
    sched::wait_object<waitqueue> wo_older(wq, &mtx);
    wo_older.arm();
    BOOST_REQUIRE(!wq.empty());
    sched::wait_object<waitqueue> wo_newer(wq, &mtx);
    wo_newer.arm();
    BOOST_REQUIRE(!wq.empty());
    wo_older.disarm();
    BOOST_REQUIRE(!wq.empty());
    wo_newer.disarm();
    BOOST_REQUIRE(wq.empty());
}

BOOST_AUTO_TEST_CASE(test_waitqueue_linked_list_3)
{
    waitqueue wq;
    mutex mtx;
    sched::wait_object<waitqueue> wo_older(wq, &mtx);
    wo_older.arm();
    BOOST_REQUIRE(!wq.empty());
    sched::wait_object<waitqueue> wo_newer_1(wq, &mtx);
    wo_newer_1.arm();
    BOOST_REQUIRE(!wq.empty());
    wo_older.disarm();
    BOOST_REQUIRE(!wq.empty());
    sched::wait_object<waitqueue> wo_newer_2(wq, &mtx);
    wo_newer_2.arm();
    BOOST_REQUIRE(!wq.empty());
    wo_newer_1.disarm();
    BOOST_REQUIRE(!wq.empty());
    wo_newer_2.disarm();
    BOOST_REQUIRE(wq.empty());
}

// A mutex whose count of holders and pending lockers the test can read.
struct counted_mutex : public mutex {
    int count_now() const { return count.load(); }
};

// Check that waking a waitqueue waiter that is already asleep in lock() of
// the waitqueue's mutex - here, re-taking it after its timer expired - leaves
// the mutex uncontended once both threads unlock it. "Wait morphing" in
// wake_one() tries to queue the waiter on the mutex, finds it there already,
// and must not count it a second time.
BOOST_AUTO_TEST_CASE(test_waitqueue_wake_waiter_blocked_on_mutex)
{
    waitqueue wq;
    counted_mutex mtx;
    std::unique_ptr<sched::thread> waiter(sched::thread::make([&] {
        sched::timer tmr(*sched::thread::current());
        WITH_LOCK(mtx) {
            tmr.set(100_ms);
            // Pass the mutex as a mutex: a derived type would pick the
            // overload that treats it as just another waitable.
            sched::thread::wait_for(static_cast<mutex&>(mtx), wq, tmr);
        }
    }));
    waiter->start();
    // Take the mutex once the waiter waits on the waitqueue.
    while (true) {
        mtx.lock();
        if (!wq.empty()) {
            break;
        }
        mtx.unlock();
        sched::thread::sleep(1_ms);
    }
    // Hold it until the waiter's timer expires and the waiter sleeps in lock().
    while (mtx.count_now() != 2 ||
           waiter->get_status() != sched::thread::status::waiting) {
        sched::thread::sleep(1_ms);
    }
    wq.wake_one(mtx);
    mtx.unlock();
    waiter->join();
    // Check that no lock() or queued waiter is still counted.
    BOOST_REQUIRE_EQUAL(mtx.count_now(), 0);
}

OSV_ELF_MLOCK_OBJECT();
