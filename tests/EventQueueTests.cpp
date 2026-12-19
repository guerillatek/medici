#include "medici/event_queue/EventQueue.hpp"
#include "medici/timers/EndpointTimer.hpp"

#include <algorithm>
#include <boost/test/unit_test.hpp>
#include <format>
#include <list>
#include <memory>
#include <random>
#include <set>
#include <vector>

namespace utf = boost::unit_test;

namespace medici::tests {

struct MockEndpointEventPollMgr {
  Expected registerEndpoint(IEndpointEventDispatch &) { return {}; }
  ExpectedEventsCount pollAndDispatchEndpointsEvents() {
    return dispatchedEvents;
  }

  std::uint32_t dispatchedEvents{0};
};

struct TestClock {
  TestClock(TimePoint &currentTime) : _currentTime{currentTime} {}

  auto operator()() const { return _currentTime; }

  TimePoint &_currentTime;
};

struct TrackedPayload {
  explicit TrackedPayload(int &destroyed) : destroyed{destroyed} {}
  ~TrackedPayload() { ++destroyed; }
  int &destroyed;
};

struct ThrowingPayload {
  ThrowingPayload() { throw std::runtime_error("construction failed"); }
};

struct EventQueueTestHarness {
  MockEndpointEventPollMgr endpointPollMgr{};
  using EventQueueT =
      event_queue::EventQueue<MockEndpointEventPollMgr, TestClock, 1024, 1024>;

  EventQueueTestHarness() {}

  Expected insertSorted(int value) {
    auto insertAt =
        std::ranges::find_if(_producerList, [value](int existingEntry) {
          return value < existingEntry;
        });
    _producerList.insert(insertAt, value);
    return {};
  }

  Expected insertSorted(const std::string &value) {
    _producerSet.insert(value);
    return {};
  }

  TimePoint currentTime{parseTimestamp("2024-11-25T04:10:25.000000000")};

  // Adds one microsecond tick to the current time for every event
  // cycle
  void setupTestClock() {
    _eventQueue.postAsyncAction([this]() -> event_queue::AsyncExpected {
      currentTime += std::chrono::microseconds{1};
      return false;
    });
  }

  std::list<int> _producerList{};
  std::multiset<std::string> _producerSet{};
  std::uint32_t _asyncAttempts{0};

  EventQueueT _eventQueue{"UnitTest", endpointPollMgr, TestClock{currentTime},
                          5, std::chrono::microseconds{10}};
};

} // namespace medici::tests

BOOST_FIXTURE_TEST_SUITE(MediciUnitTests, medici::tests::EventQueueTestHarness);

BOOST_AUTO_TEST_CASE(ASYNC_MULTI_PRODUCER_RUN_TEST) {
  //
  using namespace medici::event_queue;

  auto threadProducerFunction = [this]() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> distrib(0, 1000);

    // Wait until the consuming queue is active otherwise the action
    // will not post through it's thread specific queue and will post to
    // the local queue in a thread unsafe manner
    while (!_eventQueue.isActive()) {
      std::this_thread::sleep_for(std::chrono::microseconds{1});
    }

    for (int n = 0; n != 1000; ++n) {
      _eventQueue.postAction([&distrib, &gen, this]() {
        // This code runs on the main(consuming) thread
        insertSorted(distrib(gen));
        return Expected{};
      });

      std::this_thread::sleep_for(
          std::chrono::microseconds{distrib(gen) % 100});
    }
  };

  // It's safe to post this action to the queue before starting it
  // because this the thread that will start and run the event loop.
  // The asynchronous action below will run repeatedly in the event
  // until it return true or an error.
  _eventQueue.postAsyncAction([this]() -> AsyncExpected {
    //
    ++_asyncAttempts;
    auto entries = _producerList.size();
    if (entries < 5000) {
      return false;
    }
    // The producers have finished so stop the queue
    // making this the last cycle
    _eventQueue.stop();
    auto activeValue = *_producerList.begin();

    // Validate the content
    for (auto value : _producerList) {
      if (activeValue > value) {
        return std::unexpected("Producer Test failed with thread sync error");
      }
      if (value > activeValue) {
        activeValue = value;
      }
    }
    std::cout << "Producers finished! Terminating the loop" << std::endl;
    // Terminate the async cycle
    return true;
  });

  std::thread p1(threadProducerFunction);
  std::thread p2(threadProducerFunction);
  std::thread p3(threadProducerFunction);
  std::thread p4(threadProducerFunction);
  std::thread p5(threadProducerFunction);

  BOOST_CHECK(_eventQueue.start());

  p1.join();
  p2.join();
  p3.join();
  p4.join();
  p5.join();

  BOOST_CHECK(_asyncAttempts > 0);
}

BOOST_AUTO_TEST_CASE(PRECISION_TIMED_EVENT_TEST) {
  using namespace medici::event_queue;
  medici::TimePoint eventTime{
      medici::parseTimestamp("2024-11-25T04:10:25.000010000")};
  bool testPassed = false;
  setupTestClock();
  _eventQueue.postPrecisionTimedAction(eventTime,
                                       [&, this]() -> medici::Expected {
                                         _eventQueue.stop();
                                         testPassed = eventTime == currentTime;
                                         return {};
                                       });
  auto result = _eventQueue.start();
  BOOST_CHECK(result);
  BOOST_CHECK(testPassed);
  // Because the fake clock in this test case is using the aynch event queue to
  // update the time when we stop the queue the event loop it will have added an
  // extra tick because the precision timed events, have the highest priority in
  // the event cycle
  BOOST_CHECK_EQUAL(eventTime + std::chrono::microseconds{1}, currentTime);
}

BOOST_AUTO_TEST_CASE(IDLE_TIMED_EVENT_TEST) {
  using namespace medici::event_queue;
  medici::TimePoint eventTime{
      medici::parseTimestamp("2024-11-25T04:10:25.000010000")};
  bool testPassed = false;
  _eventQueue.postIdleTimedAction(eventTime, [&, this]() -> medici::Expected {
    _eventQueue.stop();
    testPassed = eventTime == currentTime;
    return {};
  });
  // Can't fake idleness with active event loop so we pump the event loop
  // manually
  _eventQueue.pumpEvents();

  // Time hasn't occurred
  BOOST_CHECK(!testPassed);

  currentTime = eventTime;
  endpointPollMgr.dispatchedEvents = 1;
  _eventQueue.pumpEvents();
  // Time has occurred but we have endpoint activity
  BOOST_CHECK(!testPassed);

  // No endpoint activity in event cycle
  // so idle events should fire
  endpointPollMgr.dispatchedEvents = 0;
  _eventQueue.pumpEvents();
  BOOST_CHECK(testPassed);
}

BOOST_AUTO_TEST_CASE(MULTI_PRODUCER_PAYLOAD_RUN_TEST) {

  //
  using namespace medici::event_queue;

  auto threadProducerFunction = [this]() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> distrib(0, 1000);

    // Wait until the consuming queue is active otherwise the action
    // will not post through it's thread specific queue and will post to
    // the local queue in a thread unsafe manner
    while (!_eventQueue.isActive()) {
      std::this_thread::sleep_for(std::chrono::microseconds{1});
    }

    for (int n = 0; n != 1000; ++n) {
      auto expectedObject =
          _eventQueue.getNextActionObject<std::array<char, 20>>();
      if (!expectedObject) {
        throw std::runtime_error(expectedObject.error());
      }
      sprintf(expectedObject.value()->data(), "%d", distrib(gen));
      _eventQueue.postAction(
          [payload = std::move(expectedObject.value()), this]() {
            // This code runs on the main(consuming) thread
            insertSorted(payload->data());
            return Expected{};
          });
      std::this_thread::sleep_for(
          std::chrono::microseconds{distrib(gen) % 100});
    }
  };

  // It's safe to post this action to the queue before starting it
  // because this the thread that will start and run the event loop.
  // The asynchronous action below will run repeatedly in the event
  // until it return true or an error.
  _eventQueue.postAsyncAction([this]() -> AsyncExpected {
    //
    ++_asyncAttempts;
    auto entries = _producerSet.size();
    if (entries < 5000) {
      return false;
    }
    // The producers have finished so stop the queue
    // making this the last cycle
    _eventQueue.stop();
    auto activeValue = *_producerSet.begin();

    // Validate the content
    for (auto value : _producerSet) {
      if (activeValue > value) {
        return std::unexpected("Producer Test failed with thread sync error");
      }
      if (value > activeValue) {
        activeValue = value;
      }
    }
    std::cout << "Producers finished! Terminating the loop" << std::endl;
    // Terminate the async cycle
    return true;
  });

  std::thread p1(threadProducerFunction);
  std::thread p2(threadProducerFunction);
  std::thread p3(threadProducerFunction);
  std::thread p4(threadProducerFunction);
  std::thread p5(threadProducerFunction);

  BOOST_CHECK(_eventQueue.start());

  p1.join();
  p2.join();
  p3.join();
  p4.join();
  p5.join();

  BOOST_CHECK(_asyncAttempts > 0);
}

BOOST_AUTO_TEST_CASE(DISPATCH_ACTION_TEST) {
  using namespace medici::event_queue;
  const auto hostThreadId = std::this_thread::get_id();
  bool inlineDispatched = false;
  bool deferredDispatched = false;
  std::thread::id deferredThreadId{};

  auto producer = std::thread([&, this]() {
    while (!_eventQueue.isActive()) {
      std::this_thread::sleep_for(std::chrono::microseconds{1});
    }
    // Called off the hosting thread; must defer to postAction and run
    // on the hosting thread.
    _eventQueue.dispatchAction([&]() -> medici::Expected {
      deferredThreadId = std::this_thread::get_id();
      deferredDispatched = true;
      return {};
    });
  });

  _eventQueue.postAction([&, this]() -> medici::Expected {
    // Running on the hosting thread; dispatchAction must execute inline.
    bool executed = false;
    auto result = _eventQueue.dispatchAction([&executed]() -> medici::Expected {
      executed = true;
      return {};
    });
    inlineDispatched = executed;
    return result;
  });

  _eventQueue.postAsyncAction([&, this]() -> AsyncExpected {
    if (!inlineDispatched || !deferredDispatched) {
      return false;
    }
    _eventQueue.stop();
    return true;
  });

  BOOST_CHECK(_eventQueue.start());
  producer.join();

  BOOST_CHECK(inlineDispatched);
  BOOST_CHECK(deferredDispatched);
  BOOST_CHECK(deferredThreadId == hostThreadId);
}

BOOST_AUTO_TEST_CASE(OBJECT_OWNERSHIP_AND_SLOT_REUSE) {
  using namespace medici::event_queue;
  using Queue = EventQueue<medici::tests::MockEndpointEventPollMgr,
                           medici::tests::TestClock, 128, 2>;
  Queue queue{"small", endpointPollMgr, medici::tests::TestClock{currentTime},
              0, std::chrono::microseconds{0}};
  int destroyed = 0;
  auto first =
      queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed);
  auto second =
      queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed);
  BOOST_REQUIRE(first);
  BOOST_REQUIRE(second);
  BOOST_CHECK(
      !queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed));

  first->reset();
  BOOST_CHECK_EQUAL(destroyed, 1);
  auto third =
      queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed);
  BOOST_REQUIRE(third);
  BOOST_CHECK(second->get() != third->get());

  ObjectPtr<medici::tests::TrackedPayload> retained;
  BOOST_REQUIRE(queue.postAction(
      [object = std::move(*third), &retained]() mutable -> Expected {
        retained = std::move(object);
        return {};
      }));
  BOOST_REQUIRE(queue.pumpEvents());
  BOOST_CHECK_EQUAL(destroyed, 1);
  BOOST_CHECK(
      !queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed));
  retained.reset();
  BOOST_CHECK_EQUAL(destroyed, 2);
  BOOST_CHECK(
      queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed));
}

BOOST_AUTO_TEST_CASE(OBJECT_OUTLIVES_QUEUE_AND_FAILED_ACTION) {
  using namespace medici::event_queue;
  int destroyed = 0;
  ObjectPtr<medici::tests::TrackedPayload> retained;
  {
    using Queue = EventQueue<medici::tests::MockEndpointEventPollMgr,
                             medici::tests::TestClock, 128, 2>;
    Queue queue{"small", endpointPollMgr, medici::tests::TestClock{currentTime},
                0, std::chrono::microseconds{0}};
    auto first =
        queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed);
    auto second =
        queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed);
    BOOST_REQUIRE(first);
    BOOST_REQUIRE(second);
    retained = std::move(*first);
    BOOST_REQUIRE(queue.postAction([object = std::move(*second)]() -> Expected {
      return std::unexpected("failed action");
    }));
    BOOST_CHECK(!queue.pumpEvents());
    BOOST_CHECK_EQUAL(destroyed, 1);
  }
  BOOST_CHECK_EQUAL(destroyed, 1);
  retained.reset();
  BOOST_CHECK_EQUAL(destroyed, 2);
}

BOOST_AUTO_TEST_CASE(OBJECT_FALLBACK_REPORTS_ONLY_PRODUCER_ERRORS) {
  using namespace medici::event_queue;
  using Queue = EventQueue<medici::tests::MockEndpointEventPollMgr,
                           medici::tests::TestClock, 128, 1>;
  Queue queue{"small", endpointPollMgr, medici::tests::TestClock{currentTime},
              1, std::chrono::microseconds{0}};
  std::atomic<bool> ready{false};
  std::atomic<bool> done{false};
  std::string poolError;
  std::string registrationError;
  bool poolFallbackValid = false;
  bool registrationFallbackValid = false;

  BOOST_REQUIRE(queue.postAsyncAction([&]() -> AsyncExpected {
    if (!done.load()) {
      return false;
    }
    if (auto result = queue.stop(); !result) {
      return std::unexpected(result.error());
    }
    return true;
  }));
  std::thread registered([&] {
    while (!queue.isActive()) {
      std::this_thread::yield();
    }
    auto pooled = queue.getNextActionObject<int>(1);
    auto fallback = queue.getQueueActionObject<int>(
        [&](const std::string &error) { poolError = error; }, 2);
    poolFallbackValid = pooled && **pooled == 1 && *fallback == 2;
    ready.store(true);
    while (!done.load()) {
      std::this_thread::yield();
    }
  });
  std::thread unregistered([&] {
    while (!ready.load()) {
      std::this_thread::yield();
    }
    auto fallback = queue.getQueueActionObject<int>(
        [&](const std::string &error) { registrationError = error; }, 3);
    registrationFallbackValid = *fallback == 3;
    done.store(true);
  });

  auto result = queue.start();
  registered.join();
  unregistered.join();
  BOOST_REQUIRE(result);
  BOOST_CHECK(poolFallbackValid);
  BOOST_CHECK(poolError.empty());
  BOOST_CHECK(registrationFallbackValid);
  BOOST_CHECK(registrationError.find("No producers") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(OBJECT_CONSTRUCTION_FAILURE_AND_DISCARDED_ACTION) {
  using namespace medici::event_queue;
  int destroyed = 0;
  {
    using Queue = EventQueue<medici::tests::MockEndpointEventPollMgr,
                             medici::tests::TestClock, 128, 1>;
    Queue queue{"small", endpointPollMgr, medici::tests::TestClock{currentTime},
                0, std::chrono::microseconds{0}};
    BOOST_CHECK_THROW(
        queue.getNextActionObject<medici::tests::ThrowingPayload>(),
        std::runtime_error);
    auto object =
        queue.getNextActionObject<medici::tests::TrackedPayload>(destroyed);
    BOOST_REQUIRE(object);
    BOOST_REQUIRE(queue.postAction(
        [object = std::move(*object)]() -> Expected { return {}; }));
  }
  BOOST_CHECK_EQUAL(destroyed, 1);
}

BOOST_AUTO_TEST_CASE(OBJECT_INLINE_DISPATCH) {
  using namespace medici::event_queue;
  int destroyed = 0;
  bool called = false;
  BOOST_REQUIRE(_eventQueue.postAction([&, this]() -> Expected {
    auto object =
        _eventQueue.getNextActionObject<medici::tests::TrackedPayload>(
            destroyed);
    if (!object) {
      return std::unexpected(object.error());
    }
    auto result = _eventQueue.dispatchAction(
        [object = std::move(*object), &called]() -> Expected {
          called = true;
          return {};
        });
    BOOST_CHECK_EQUAL(destroyed, 1);
    return result;
  }));
  BOOST_REQUIRE(
      _eventQueue.postAction([this]() { return _eventQueue.stop(); }));
  BOOST_REQUIRE(_eventQueue.start());
  BOOST_CHECK(called);
}

BOOST_AUTO_TEST_SUITE_END();
