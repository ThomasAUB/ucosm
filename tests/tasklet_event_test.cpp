#include "tests.hpp"
#include "doctest.h"

#include "ucosm/tasklet/tasklet_scheduler.hpp"
#include <new>
#include <vector>

// Tests for TaskletEvent : an event is an object owned by the code that
// signals it, so that independent modules never share an identifier space.
//
// Everything here is synchronous : the deferred execution is a flag, run by
// pump(), so that a test can signal and inspect without racing anything.

namespace {

    using namespace ucosm;

    tick_t g_now = 0;
    bool g_pending = false;
    void (*g_handler)(void*) = nullptr;
    void* g_context = nullptr;

    tick_t getTick() { return g_now; }

    void requestExecution() { g_pending = true; }

    void installHandler(void (*inHandler)(void*), void* inContext) {
        g_handler = inHandler;
        g_context = inContext;
    }

    const TaskletBackend event_backend {
        getTick,
        requestExecution,
        installHandler,
        nullptr,
        nullptr,
        nullptr
    };

    // a scheduler that is never dispatched, to check the binding rules
    const TaskletBackend idle_backend { getTick };

    void resetHarness() {
        g_now = 0;
        g_pending = false;
        g_handler = nullptr;
        g_context = nullptr;
    }

    void pump() {
        for (int guard = 0; guard < 100; ++guard) {
            if (!g_pending) {
                return;
            }
            g_pending = false;
            if (g_handler) {
                g_handler(g_context);
            }
        }
        FAIL("the scheduler did not settle");
    }

    struct RecordTask : ITasklet {
        RecordTask(int inID, std::vector<int>& outLog) : mID(inID), mLog(outLog) {}
        void run() override { mLog.push_back(mID); }
        int mID;
        std::vector<int>& mLog;
    };

}

TEST_CASE("TaskletEvent - waiting through a const reference") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent event;

    std::vector<int> log;
    RecordTask t(1, log);

    // what an owner hands out : a wait-only view of its event
    const TaskletEvent& view = event;
    t.waitForEvent(view);
    CHECK(t.getEvent() == &event);
    REQUIRE(sched.addTask(t));

    event.signal();
    pump();
    CHECK(log == std::vector<int> { 1 });
}

TEST_CASE("TaskletEvent - a signal sent before any wait is dropped") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent event;

    std::vector<int> log;
    RecordTask t(1, log);

    event.signal();
    CHECK_FALSE(g_pending);

    t.waitForEvent(event);
    REQUIRE(sched.addTask(t));
    pump();
    CHECK(log.empty());

    event.signal();
    pump();
    CHECK(log == std::vector<int> { 1 });
}

TEST_CASE("TaskletEvent - independent events don't interfere") {

    resetHarness();
    TaskletScheduler sched(event_backend);

    // as two libraries would each declare their own
    TaskletEvent eventA;
    TaskletEvent eventB;

    std::vector<int> log;
    RecordTask a(1, log);
    RecordTask b(2, log);

    a.waitForEvent(eventA);
    b.waitForEvent(eventB);
    REQUIRE(sched.addTask(a));
    REQUIRE(sched.addTask(b));

    eventB.signal();
    pump();
    CHECK(log == std::vector<int> { 2 });

    eventA.signal();
    pump();
    CHECK(log == std::vector<int> { 2, 1 });
}

TEST_CASE("TaskletEvent - waiters of signaled events run by priority") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent eventA;
    TaskletEvent eventB;

    std::vector<int> log;
    RecordTask low(3, log);
    RecordTask high(1, log);
    RecordTask mid(2, log);

    low.setPriority(30);
    high.setPriority(10);
    mid.setPriority(20);

    low.waitForEvent(eventA);
    high.waitForEvent(eventB);
    mid.waitForEvent(eventA);

    REQUIRE(sched.addTask(low));
    REQUIRE(sched.addTask(high));
    REQUIRE(sched.addTask(mid));

    eventA.signal();
    eventB.signal();
    pump();
    CHECK(log == std::vector<int> { 1, 2, 3 });

    // coalesced : several signals before the dispatch run the waiters once
    log.clear();
    eventA.signal();
    eventA.signal();
    pump();
    CHECK(log == std::vector<int> { 2, 3 });
}

TEST_CASE("TaskletEvent - a signal sent while its waiter runs runs it again") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent event;

    // stands for an interrupt signaling while the task drains its input
    struct ResignalTask : ITasklet {
        void run() override {
            if (++mRuns == 1) {
                mEvent->signal();
            }
        }
        TaskletEvent* mEvent = nullptr;
        int mRuns = 0;
    };

    ResignalTask t;
    t.mEvent = &event;
    t.waitForEvent(event);
    REQUIRE(sched.addTask(t));

    event.signal();
    pump();
    CHECK(t.mRuns == 2);
}

TEST_CASE("TaskletEvent - destroying an event disposes its waiters") {

    resetHarness();
    TaskletScheduler sched(event_backend);

    std::vector<int> log;
    RecordTask t(1, log);

    {
        TaskletEvent event;
        t.waitForEvent(event);
        REQUIRE(sched.addTask(t));
        CHECK(t.isLinked());
    }

    CHECK_FALSE(t.isLinked());
    CHECK_FALSE(t.isConfigured());
    CHECK(t.getEvent() == nullptr);
    CHECK_FALSE(sched.addTask(t));
}

TEST_CASE("TaskletEvent - an event binds to the scheduler of its waiters") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletScheduler other(idle_backend);
    TaskletEvent event;

    std::vector<int> log;
    RecordTask a(1, log);
    RecordTask b(2, log);

    a.waitForEvent(event);
    b.waitForEvent(event);
    REQUIRE(sched.addTask(a));
    CHECK_FALSE(other.addTask(b));

    // released lazily : the next dispatch finds it without waiters
    sched.removeTask(a);
    event.signal();
    pump();
    CHECK(log.empty());

    CHECK(other.addTask(b));
}

TEST_CASE("TaskletEvent - a destroyed scheduler releases its events") {

    resetHarness();
    TaskletEvent event;

    std::vector<int> log;
    RecordTask t(1, log);

    {
        TaskletScheduler sched(event_backend);
        t.waitForEvent(event);
        REQUIRE(sched.addTask(t));
    }

    CHECK_FALSE(t.isLinked());

    // unbound : nothing to wake
    event.signal();
    CHECK_FALSE(g_pending);

    TaskletScheduler sched(event_backend);
    REQUIRE(sched.addTask(t));

    event.signal();
    pump();
    CHECK(log == std::vector<int> { 1 });
}

TEST_CASE("TaskletEvent - a waiter switching to a timer leaves the event") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent event;

    struct SwitchTask : ITasklet {
        void run() override {
            ++mRuns;
            setPeriod(10);
        }
        int mRuns = 0;
    };

    SwitchTask t;
    t.waitForEvent(event);
    REQUIRE(sched.addTask(t));

    event.signal();
    pump();
    CHECK(t.mRuns == 1);
    CHECK(t.isWaitingForTimer());

    // no longer a waiter : the signal doesn't run it
    event.signal();
    pump();
    CHECK(t.mRuns == 1);

    g_now = 10;
    sched.poll();
    pump();
    CHECK(t.mRuns == 2);
}

TEST_CASE("TaskletEvent - destroying a pending event keeps the others pending") {

    // the pending list is pushed on its head : signaling 0, 1, 2 lists them
    // as 2, 1, 0, so each index covers another position in it
    for (int destroyed = 0; destroyed < 3; ++destroyed) {

        CAPTURE(destroyed);

        resetHarness();
        TaskletScheduler sched(event_backend);

        std::vector<int> log;
        RecordTask tasks[3] = { { 0, log }, { 1, log }, { 2, log } };

        TaskletEvent kept[2];
        int keptIndex = 0;

        {
            TaskletEvent doomed;

            for (int i = 0; i < 3; ++i) {
                tasks[i].setPriority(static_cast<priority_t>(i));
                tasks[i].waitForEvent(i == destroyed ? doomed : kept[keptIndex++]);
                REQUIRE(sched.addTask(tasks[i]));
            }

            keptIndex = 0;
            for (int i = 0; i < 3; ++i) {
                if (i == destroyed) {
                    doomed.signal();
                }
                else {
                    kept[keptIndex++].signal();
                }
            }
        }

        pump();

        std::vector<int> expected;
        for (int i = 0; i < 3; ++i) {
            if (i != destroyed) {
                expected.push_back(i);
            }
        }
        CHECK(log == expected);
        CHECK_FALSE(tasks[destroyed].isConfigured());

        // the collected events were unlinked : they can be signaled again
        log.clear();
        kept[0].signal();
        kept[1].signal();
        pump();
        CHECK(log == expected);
    }
}

TEST_CASE("TaskletEvent - destroying several pending events before a dispatch") {

    // The first destruction moves the pending list aside, the next ones
    // unlink from it : every ordered pair of 4 covers its head, middle and
    // tail, an event already moved aside and one signaled meanwhile.
    constexpr int count = 4;

    for (int first = 0; first < count; ++first) {
        for (int second = 0; second < count; ++second) {

            if (first == second) {
                continue;
            }

            for (const bool signalBetween : { false, true }) {

                CAPTURE(first);
                CAPTURE(second);
                CAPTURE(signalBetween);

                resetHarness();
                TaskletScheduler sched(event_backend);

                std::vector<int> log;
                RecordTask tasks[count] = { { 0, log }, { 1, log }, { 2, log }, { 3, log } };

                // destroyed one by one, in an order the test chooses
                alignas(TaskletEvent) unsigned char storage[count][sizeof(TaskletEvent)];
                TaskletEvent* events[count];
                for (int i = 0; i < count; ++i) {
                    events[i] = new (storage[i]) TaskletEvent;
                }

                for (int i = 0; i < count; ++i) {
                    tasks[i].setPriority(static_cast<priority_t>(i));
                    tasks[i].waitForEvent(*events[i]);
                    REQUIRE(sched.addTask(tasks[i]));
                    if (!signalBetween || i != second) {
                        events[i]->signal();
                    }
                }

                events[first]->~TaskletEvent();
                if (signalBetween) {
                    events[second]->signal();
                }
                events[second]->~TaskletEvent();

                pump();

                std::vector<int> expected;
                for (int i = 0; i < count; ++i) {
                    if (i != first && i != second) {
                        expected.push_back(i);
                    }
                }
                CHECK(log == expected);

                // nothing left listed : the survivors signal normally
                log.clear();
                for (int i = 0; i < count; ++i) {
                    if (i != first && i != second) {
                        events[i]->signal();
                    }
                }
                pump();
                CHECK(log == expected);

                for (int i = 0; i < count; ++i) {
                    if (i != first && i != second) {
                        events[i]->~TaskletEvent();
                    }
                }
            }
        }
    }
}

TEST_CASE("TaskletEvent - a scheduler destroyed with pending events clears them") {

    resetHarness();
    TaskletEvent eventA;
    TaskletEvent eventB;

    std::vector<int> log;
    RecordTask a(1, log);
    RecordTask b(2, log);

    {
        TaskletScheduler sched(event_backend);
        a.waitForEvent(eventA);
        b.waitForEvent(eventB);
        REQUIRE(sched.addTask(a));
        REQUIRE(sched.addTask(b));

        eventA.signal();
        eventB.signal();
        // destroyed before its dispatch
    }

    CHECK(log.empty());

    resetHarness();
    TaskletScheduler sched(event_backend);
    REQUIRE(sched.addTask(a));
    REQUIRE(sched.addTask(b));

    // not stuck as already pending
    eventB.signal();
    pump();
    CHECK(log == std::vector<int> { 2 });

    eventA.signal();
    pump();
    CHECK(log == std::vector<int> { 2, 1 });
}

TEST_CASE("TaskletEvent - signals during a dispatch are all delivered") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent events[4];

    // each task signals the next event, as a chain of interrupts would
    struct ChainTask : ITasklet {
        void run() override {
            ++mRuns;
            if (mNext) {
                mNext->signal();
            }
        }
        TaskletEvent* mNext = nullptr;
        int mRuns = 0;
    };

    ChainTask tasks[4];
    for (int i = 0; i < 4; ++i) {
        tasks[i].mNext = (i < 3) ? &events[i + 1] : nullptr;
        tasks[i].waitForEvent(events[i]);
        REQUIRE(sched.addTask(tasks[i]));
    }

    events[0].signal();
    pump();

    for (auto& t : tasks) {
        CHECK(t.mRuns == 1);
    }
}

TEST_CASE("TaskletEvent - adding a waiting task again keeps it waiting once") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent event;

    std::vector<int> log;
    RecordTask t1(1, log);
    RecordTask t2(2, log);
    RecordTask t3(3, log);

    t1.setPriority(1);
    t2.setPriority(2);
    t3.setPriority(2);

    for (auto* t : { &t1, &t2, &t3 }) {
        t->waitForEvent(event);
        REQUIRE(sched.addTask(*t));
    }

    // last of the list, then in the middle among equal ranks, then first
    REQUIRE(sched.addTask(t3));
    REQUIRE(sched.addTask(t2));
    REQUIRE(sched.addTask(t1));

    event.signal();
    pump();

    // re-adding moves a task behind its equals, like a fresh add
    CHECK(log == std::vector<int> { 1, 3, 2 });
}

TEST_CASE("TaskletEvent - a waiter signaled during a dispatch runs before lower ones") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent start;
    TaskletEvent urgent;

    std::vector<int> log;

    struct SignalTask : ITasklet {
        SignalTask(int inID, std::vector<int>& outLog, TaskletEvent& inEvent) :
            mID(inID), mLog(outLog), mEvent(inEvent) {}
        void run() override {
            mLog.push_back(mID);
            mEvent.signal();
        }
        int mID;
        std::vector<int>& mLog;
        TaskletEvent& mEvent;
    } low1(1, log, urgent);

    RecordTask low2(2, log);
    RecordTask high(0, log);

    low1.setPriority(5);
    low2.setPriority(6);
    high.setPriority(0);
    low1.waitForEvent(start);
    low2.waitForEvent(start);
    high.waitForEvent(urgent);
    REQUIRE(sched.addTask(low1));
    REQUIRE(sched.addTask(low2));
    REQUIRE(sched.addTask(high));

    start.signal();
    pump();

    // high is picked up as soon as low1 returns, not after low2
    CHECK(log == std::vector<int> { 1, 0, 2 });
}

TEST_CASE("TaskletEvent - a waiter signaled during a dispatch runs after queued equal ones") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent start;
    TaskletEvent late;

    std::vector<int> log;

    struct SignalTask : ITasklet {
        SignalTask(int inID, std::vector<int>& outLog, TaskletEvent& inEvent) :
            mID(inID), mLog(outLog), mEvent(inEvent) {}
        void run() override {
            mLog.push_back(mID);
            mEvent.signal();
        }
        int mID;
        std::vector<int>& mLog;
        TaskletEvent& mEvent;
    } first(0, log, late);

    RecordTask queuedMid(1, log);
    RecordTask queuedLow(2, log);
    RecordTask lateHigh(3, log);
    RecordTask lateMid(4, log);

    first.setPriority(0);
    queuedMid.setPriority(2);
    queuedLow.setPriority(3);
    lateHigh.setPriority(1);
    lateMid.setPriority(2);

    first.waitForEvent(start);
    queuedMid.waitForEvent(start);
    queuedLow.waitForEvent(start);
    lateHigh.waitForEvent(late);
    lateMid.waitForEvent(late);

    REQUIRE(sched.addTask(first));
    REQUIRE(sched.addTask(queuedMid));
    REQUIRE(sched.addTask(queuedLow));
    REQUIRE(sched.addTask(lateHigh));
    REQUIRE(sched.addTask(lateMid));

    start.signal();
    pump();

    // lateMid has the priority of queuedMid, which was queued first
    CHECK(log == std::vector<int> { 0, 3, 1, 4, 2 });
}

TEST_CASE("TaskletEvent - a signal to a waiter queued in the dispatch isn't dropped") {

    resetHarness();
    TaskletScheduler sched(event_backend);
    TaskletEvent trigger;
    TaskletEvent event;

    std::vector<int> log;

    // signals the event the queued task waits for, while that task is in the
    // run list rather than the event's waiter list
    struct SignalTask : ITasklet {
        SignalTask(std::vector<int>& outLog, TaskletEvent& inEvent) :
            mLog(outLog), mEvent(inEvent) {}
        void run() override {
            mLog.push_back(0);
            mEvent.signal();
        }
        std::vector<int>& mLog;
        TaskletEvent& mEvent;
    } first(log, event);

    RecordTask queued(1, log);

    first.setPriority(0);
    queued.setPriority(1);
    first.waitForEvent(trigger);
    queued.waitForEvent(event);
    REQUIRE(sched.addTask(first));
    REQUIRE(sched.addTask(queued));

    trigger.signal();
    event.signal();
    pump();

    // the event, found without waiters within the dispatch, is kept pending
    // and wakes the queued task again once it waits for it
    CHECK(log == std::vector<int> { 0, 1, 1 });

    // still bound : a later signal is delivered
    event.signal();
    pump();
    CHECK(log == std::vector<int> { 0, 1, 1, 1 });
}
