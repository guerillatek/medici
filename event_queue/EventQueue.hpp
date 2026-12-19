#pragma once

#include <array>
#include <atomic>
#include <boost/lockfree/spsc_queue.hpp>
#include <concepts>
#include <cstddef>
#include <deque>
#include <expected>
#include <iostream>
#include <memory>
#include <optional>
#include <queue>
#include <ranges>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "medici/sockets/concepts.hpp"
#include "medici/time.hpp"

#include "concepts.hpp"
#include "medici/IEndpointEventDispatch.hpp"

namespace medici::event_queue {

struct PrioritizedCallable {
  PrioritizedCallable(TimePoint eventTime, CallableC auto &&callable)
      : _eventTime{eventTime}, _action{std::move(callable)} {}

  auto eventTime() const { return _eventTime; }

  auto applyAction() const { return _action(); }

private:
  TimePoint _eventTime;
  CallableT _action;

  friend bool operator>(const PrioritizedCallable &lhs,
                        const PrioritizedCallable &rhs) {
    return lhs._eventTime > rhs._eventTime;
  }
};

using PayloadPtr = std::uint8_t *;
using ExpectedBuffer = std::expected<PayloadPtr, std::string>;

template <typename T> struct PayloadDeleter {
  std::shared_ptr<std::atomic<bool>> occupied;

  void operator()(T *object) const {
    if (occupied) {
      std::destroy_at(object);
      occupied->store(false, std::memory_order_release);
    } else {
      delete object;
    }
  }
};

template <typename T> using ObjectPtr = std::unique_ptr<T, PayloadDeleter<T>>;
template <typename T>
using ExpectedObject = std::expected<ObjectPtr<T>, std::string>;

template <std::size_t PayloadSize>
struct alignas(std::max_align_t) PayloadEntry {
  std::array<std::uint8_t, PayloadSize> bytes;
  std::atomic<bool> occupied{false};

  auto data() noexcept { return bytes.data(); }
};

template <std::size_t PayloadSize, std::size_t Capacity> class PayloadPool {
public:
  using Entry = PayloadEntry<PayloadSize>;

  PayloadPool() {}

  Entry *acquire() {
    for (std::size_t i = 0; i < Capacity; ++i) {
      auto &entry = _entries[_next];
      _next = (_next + 1) % Capacity;
      bool available = false;
      if (entry.occupied.compare_exchange_strong(available, true,
                                                 std::memory_order_acquire,
                                                 std::memory_order_relaxed)) {
        return &entry;
      }
    }
    return nullptr;
  }

private:
  static_assert(Capacity > 0);
  std::array<Entry, Capacity> _entries;
  std::size_t _next{};
};

template <typename T, typename Pool, typename... ConstructorArgs>
ExpectedObject<T> constructPayloadObject(const std::shared_ptr<Pool> &pool,
                                         ConstructorArgs &&...args) {
  auto *entry = pool->acquire();
  if (!entry) {
    return std::unexpected("Action payload store has reached capacity");
  }
  auto occupied = std::shared_ptr<std::atomic<bool>>(pool, &entry->occupied);
  try {
    auto *object = std::construct_at(reinterpret_cast<T *>(entry->data()),
                                     std::forward<ConstructorArgs>(args)...);
    return ObjectPtr<T>{object, PayloadDeleter<T>{std::move(occupied)}};
  } catch (...) {
    occupied->store(false, std::memory_order_release);
    throw;
  }
}

template <std::uint32_t PayloadSize, std::uint32_t MaxProducerQueueSize>
class ThreadSpecificQueue {
public:
  using QueueT = boost::lockfree::spsc_queue<
      PostEntry, boost::lockfree::capacity<MaxProducerQueueSize>>;

  void push(CallableC auto &&action) {
    if (_preparedEntry) {
      _preparedEntry->action = std::move(action);
      while (!_queue.push(*_preparedEntry))
        ;
      _preparedEntry.reset();
      return;
    }
    while (!(_queue.push(PostEntry{action, {}})))
      ;
  }
  auto empty() { return _queue.empty(); }

  void pop(PostEntry &poppedEntry) {
    while (!_queue.pop(poppedEntry))
      ;
  }

  auto &front() { return _queue.front(); }

  void pop_front() {
    PostEntry entry;
    pop(entry);
  }

  ExpectedBuffer getNextActionPayload() {
    while (!_queue.write_available())
      ;
    if (_preparedEntry) {
      return std::unexpected(
          "Action payload already engaged for next queue entry");
    }
    auto *entry = _payloads->acquire();
    if (!entry) {
      return std::unexpected("Action payload store has reached capacity");
    }
    auto occupied =
        std::shared_ptr<std::atomic<bool>>(_payloads, &entry->occupied);
    _preparedEntry =
        PostEntry{{}, [occupied]() {
                    occupied->store(false, std::memory_order_release);
                  }};
    return entry->data();
  }

  template <typename T, typename... ConstructorArgs>
  ExpectedObject<T> getNextActionObject(ConstructorArgs &&...args) {
    static_assert(alignof(T) <= alignof(PayloadEntry<PayloadSize>),
                  "Requested action object type exceeds queue entry payload "
                  "alignment");
    if constexpr (sizeof(T) > PayloadSize) {
      static_assert(false,
                    "Requested action object type exceeds size of queue entry "
                    "payload");
    }
    return constructPayloadObject<T>(_payloads,
                                     std::forward<ConstructorArgs>(args)...);
  }

private:
  std::shared_ptr<PayloadPool<PayloadSize, MaxProducerQueueSize>> _payloads =
      std::make_shared<PayloadPool<PayloadSize, MaxProducerQueueSize>>();
  std::optional<PostEntry> _preparedEntry{};
  QueueT _queue;
};

template <typename EndpointEventPollMgrT, ClockNowC ClockT,
          std::uint32_t PayloadSize = 1024,
          std::uint32_t MaxProducerQueueSize = 1024 * 64>
class EventQueue : public IEventQueue {
  using ActiveThreadId = std::optional<std::thread::id>;
  using ThreadSpecificQueueT =
      ThreadSpecificQueue<PayloadSize, MaxProducerQueueSize>;
  struct ThreadQueuePair {
    std::thread::id threadId{};
    ThreadSpecificQueueT producerQueue{};
  };

  using ExternalThreadProducerQueue = std::vector<ThreadQueuePair>;
  using LocalAsyncQueue = std::deque<PostEntry>;
  using TimedEventQueue =
      std::priority_queue<PrioritizedCallable, std::vector<PrioritizedCallable>,
                          std::greater<PrioritizedCallable>>;

  struct ObjectAllocationError {
    std::string message;
    bool producerRegistrationFailed;
  };

public:
  EventQueue(const std::string &queueName,
             EndpointEventPollMgrT &endpointEventPollMgr, const ClockT &clock,
             std::uint32_t maxProducerThreads,
             std::chrono::microseconds inActivitySleepDuration)
      : _queueName{queueName}, _externalProducerQueue{maxProducerThreads},
        _endpointEventPollMgr{endpointEventPollMgr}, _clock{clock},
        _maxProducerThreads{maxProducerThreads},
        _inActivitySleepDuration{inActivitySleepDuration} {}

  ExpectedBuffer getNextActionPayload() {
    if (!_activeThreadId || (std::this_thread::get_id() == *_activeThreadId)) {
      if (_preparedEntry) {
        return std::unexpected(std::format(
            "Action payload already engaged for next queue[{}] entry",
            _queueName));
      }
      auto *entry = _payloads->acquire();
      if (!entry) {
        return std::unexpected(std::format(
            "Local Async store on event queue[{}] has reached capacity "
            "Next action payload cannot be allocated",
            _queueName));
      }
      auto occupied =
          std::shared_ptr<std::atomic<bool>>(_payloads, &entry->occupied);
      _preparedEntry =
          PostEntry{{}, [occupied]() {
                      occupied->store(false, std::memory_order_release);
                    }};
      return entry->data();
    }
    auto findResult = getThreadProducerQueueEntry();
    if (!findResult) {
      return std::unexpected(findResult.error());
    }
    auto &targetQueueEntry = findResult.value();
    return targetQueueEntry->producerQueue.getNextActionPayload();
  }

  template <typename T, typename... ConstructorArgs>
  ExpectedObject<T> getNextActionObject(ConstructorArgs &&...args) {
    auto result =
        getNextActionObjectImpl<T>(std::forward<ConstructorArgs>(args)...);
    if (!result) {
      return std::unexpected(std::move(result.error().message));
    }
    return std::move(*result);
  }

  template <typename T, typename Alert, typename... ConstructorArgs>
    requires std::invocable<Alert, const std::string &> &&
             std::same_as<std::invoke_result_t<Alert, const std::string &>,
                          void>
  ObjectPtr<T> getQueueActionObject(Alert &&alert, ConstructorArgs &&...args) {
    auto result =
        getNextActionObjectImpl<T>(std::forward<ConstructorArgs>(args)...);
    if (result) {
      return std::move(*result);
    }
    if (result.error().producerRegistrationFailed) {
      std::forward<Alert>(alert)(result.error().message);
    }
    return ObjectPtr<T>{new T(std::forward<ConstructorArgs>(args)...)};
  }

private:
  template <typename T, typename... ConstructorArgs>
  std::expected<ObjectPtr<T>, ObjectAllocationError>
  getNextActionObjectImpl(ConstructorArgs &&...args) {
    static_assert(alignof(T) <= alignof(PayloadEntry<PayloadSize>),
                  "Requested action object type exceeds queue entry payload "
                  "alignment");
    if (!_activeThreadId || (std::this_thread::get_id() == *_activeThreadId)) {
      if constexpr (sizeof(T) > PayloadSize) {
        static_assert(
            false, "Requested action object type exceeds size of queue entry "
                   "payload");
      }
      auto result = constructPayloadObject<T>(
          _payloads, std::forward<ConstructorArgs>(args)...);
      if (!result) {
        return std::unexpected(
            ObjectAllocationError{std::format("Error on event queue[{}]. {}",
                                              _queueName, result.error()),
                                  false});
      }
      return std::move(*result);
    }
    auto findResult = getThreadProducerQueueEntry();
    if (!findResult) {
      return std::unexpected(ObjectAllocationError{findResult.error(), true});
    }
    auto &targetQueueEntry = findResult.value();
    auto result =
        targetQueueEntry->producerQueue.template getNextActionObject<T>(
            std::forward<ConstructorArgs>(args)...);
    if (!result) {
      return std::unexpected(
          ObjectAllocationError{std::format("Error on event queue[{}]. {}",
                                            _queueName, result.error()),
                                false});
    }
    return std::move(*result);
  }

public:
  template <CallableC T> Expected postAction(T &&action) {
    if constexpr (!std::copy_constructible<std::decay_t<T>>) {
      // PostEntry uses std::function and the SPSC queue copies its entries.
      auto sharedAction =
          std::make_shared<std::decay_t<T>>(std::forward<T>(action));
      return postAction([sharedAction]() { return (*sharedAction)(); });
    } else {
      if (!_activeThreadId ||
          (std::this_thread::get_id() == *_activeThreadId)) {
        if (_preparedEntry) {
          _preparedEntry->action = std::move(action);
          _localEventQueue.emplace_back(*_preparedEntry);
          _preparedEntry.reset();
          return {};
        }

        _localEventQueue.emplace_back(PostEntry{std::move(action), {}});

        return {};
      }
      auto findResult = getThreadProducerQueueEntry();
      if (!findResult) {
        return std::unexpected(findResult.error());
      }
      auto &targetQueueEntry = findResult.value();
      targetQueueEntry->producerQueue.push(CallableT{std::move(action)});
      return {};
    }
  }

  template <CallableC T> Expected dispatchAction(T &&action) {
    // Only execute inline when invoked from the thread actively hosting the
    // queue; otherwise defer to postAction.
    if (_activeThreadId && (std::this_thread::get_id() == *_activeThreadId)) {
      if (_preparedEntry) {
        // Consume the prepared payload entry just like a posted action would,
        // destroying the payload once the action has run.
        auto preparedEntry = *_preparedEntry;
        _preparedEntry.reset();
        auto result = action();
        if (preparedEntry.payloadDeleteFunction) {
          preparedEntry.payloadDeleteFunction();
        }
        return result;
      }
      return action();
    }
    return postAction<T>(std::forward<T>(action));
  }

  template <AsyncCallableC T> Expected postAsyncAction(T &&action) {

    if (_preparedEntry) {
      return std::unexpected(
          std::format("Error on event queue[{}]. Thread local payloads are not "
                      "supported for async actions!!",
                      _queueName));
    }
    auto asyncCallableWrapper = [action = std::move(action),
                                 this]() mutable -> Expected {
      auto result = action();
      if (!result) {
        return std::unexpected(result.error());
      }
      bool finished = result.value();
      if (finished) {
        // action completed
        return {};
      }
      // Action did not complete and needs to attempted again
      return postAsyncAction<T>(std::move(action));
    };

    if (!_activeThreadId || (std::this_thread::get_id() == *_activeThreadId)) {
      _localEventQueue.emplace_back(std::move(asyncCallableWrapper));
      return {};
    }
    return postAction<decltype(asyncCallableWrapper)>(
        std::move(asyncCallableWrapper));
  }

  template <CallableC T>
  Expected postPrecisionTimedAction(TimePoint timePoint, T &&action) {
    if (_preparedEntry) {
      if (_preparedEntry->payloadDeleteFunction) {
        _preparedEntry->payloadDeleteFunction();
      }
      _preparedEntry.reset();
      return std::unexpected(
          std::format("Error on queue[{}], Thread local payloads are not "
                      "supported for timed events!!",
                      _queueName));
    }
    if (_clock() > timePoint) {
      return std::unexpected(std::format(
          "Error on event queue[{}]. Posting timed action for expired "
          "time={}, currentTime={}",
          _queueName, timePoint, _clock()));
    }

    if (!_activeThreadId || (std::this_thread::get_id() == *_activeThreadId)) {
      _precisionTimedEvents.push(
          PrioritizedCallable{timePoint, std::move(action)});
      return Expected{};
    }

    auto actionToPost = [timePoint, action = std::move(action), this] mutable {
      _precisionTimedEvents.push(
          PrioritizedCallable{timePoint, std::move(action)});
      return Expected{};
    };
    return postAction<decltype(actionToPost)>(std::move(actionToPost));
  }

  template <CallableC T>
  Expected postIdleTimedAction(TimePoint timePoint, T &&action) {
    if (_clock() > timePoint) {
      return std::unexpected(
          std::format("Error on event queue[{}]. Cannot post timed action for "
                      "expired time={}, currentTime={}",
                      _queueName, timePoint, _clock()));
    }

    if (!_activeThreadId || (std::this_thread::get_id() == *_activeThreadId)) {
      _idleTimedEvents.push(PrioritizedCallable{timePoint, std::move(action)});
    }
    auto actionToPost = [timePoint, action = std::move(action), this] mutable {
      _idleTimedEvents.push(PrioritizedCallable{timePoint, std::move(action)});
      return Expected{};
    };
    return postAction<decltype(actionToPost)>(std::move(actionToPost));
  }

  Expected start() {
    if (_activeThreadId) {
      return std::unexpected(std::format(
          "Event queue[{}] already active cannot be started", _queueName));
    }
    _activeThreadId = std::this_thread::get_id();
    _isActive = true;
    Expected result;
    while (_activeThreadId && result) {
      result = runEventCycle();
      if (!result) {
        return result;
      }
    }
    return result;
  }

  Expected stop() {
    if (!_activeThreadId) {
      return std::unexpected(std::format(
          "Invalid stop request. Event queue[{}] is not active", _queueName));
    }
    return postAction([this]() {
      _activeThreadId.reset();
      _isActive = false;
      return Expected{};
    });
  }

  Expected pumpEvents() {
    if (_activeThreadId) {
      return std::unexpected(std::format(
          "Cannot pump events on an active event queue[{}]", _queueName));
    }
    return runEventCycle();
  }

  // This should only used by external threads checking
  // activity at startup periods otherwise they should assume
  // the event loop is active during normal operations and avoid
  // incurring an atomic memory barrier.
  bool isActive() const { return _isActive; }

  auto &getClock() const { return _clock; }

  ClockNowT getClockNow() const override { return _clock; }

private:
  Expected runEventCycle() {
    // Fire all precision timed events that are ready
    size_t dispatchedEvents = 0;
    while (!_precisionTimedEvents.empty() &&
           (_precisionTimedEvents.top().eventTime() <= _clock())) {
      auto topAction = _precisionTimedEvents.top();
      auto eventResult = topAction.applyAction();
      _precisionTimedEvents.pop();
      if (!eventResult) {
        return eventResult;
      }
      ++dispatchedEvents;
    }

    // Check and dispatch for endpoint events
    auto expectedEventCount =
        _endpointEventPollMgr.pollAndDispatchEndpointsEvents();
    if (!expectedEventCount) {
      return std::unexpected{expectedEventCount.error()};
    }
    dispatchedEvents +=
        expectedEventCount.value(); // FIXME: YO : potential decrease and
                                    // overflow. Value should be unsigned(?)

    // Check for async operations on local queue
    if (!_localEventQueue.empty()) {
      if (!_localEventQueue.front().action) {
        return std::unexpected(std::format("Error on event queue[{}]. Empty "
                                           "action placed on local async queue",
                                           _queueName));
      }
      auto result = _localEventQueue.front().action();
      if (_localEventQueue.front().payloadDeleteFunction) {
        _localEventQueue.front().payloadDeleteFunction();
        _localEventQueue.front().payloadDeleteFunction = {};
      }
      _localEventQueue.pop_front();
      ++dispatchedEvents;
      if (!result) {
        return result;
      }
    }

    // poll the external thread producers
    for (size_t queueIndex = 0;
         queueIndex < _activeProducers.load(std::memory_order_relaxed);
         ++queueIndex) {

      auto &producerQueueEntry = _externalProducerQueue[queueIndex];
      auto &producerQueue = producerQueueEntry.producerQueue;

      if (!producerQueue.empty()) {
        auto result = producerQueue.front().action();
        if (producerQueue.front().payloadDeleteFunction) {
          producerQueue.front().payloadDeleteFunction();
          producerQueue.front().payloadDeleteFunction = {};
        }
        ++dispatchedEvents;
        producerQueue.pop_front();
        if (!result) {
          return result;
        }
      }
    }

    // Check for idleness
    if (dispatchedEvents == 0) {
      // Fire all idle timed events that are ready
      while (!_idleTimedEvents.empty() &&
             (_idleTimedEvents.top().eventTime() <= _clock())) {
        auto eventResult = _idleTimedEvents.top().applyAction();
        _idleTimedEvents.pop();
        if (!eventResult) {
          return eventResult;
        }
        ++dispatchedEvents;
      }
    }

    // Check for inactivity
    if (dispatchedEvents == 0) {
      std::this_thread::sleep_for(_inActivitySleepDuration);
    }
    return {};
  }
  std::string _queueName{};
  ExternalThreadProducerQueue _externalProducerQueue{};
  using ProducerQueueEntry = typename ExternalThreadProducerQueue::iterator;

  std::expected<ProducerQueueEntry, std::string> getThreadProducerQueueEntry() {
    const auto currentThreadId = std::this_thread::get_id();
    thread_local std::optional<size_t> cachedQueueIndex{};

    if (cachedQueueIndex) {
      const auto activeProducerCount =
          _activeProducers.load(std::memory_order_acquire);
      if (*cachedQueueIndex < activeProducerCount) {
        auto &cachedEntry = _externalProducerQueue[*cachedQueueIndex];
        if (cachedEntry.threadId == currentThreadId) {
          return _externalProducerQueue.begin() + *cachedQueueIndex;
        }
      }
      cachedQueueIndex.reset();
    }

    auto isTargetThread = [](const ThreadQueuePair &x) {
      return x.threadId == std::this_thread::get_id();
    };

    auto entry = std::ranges::find_if(_externalProducerQueue, isTargetThread);

    if (entry != _externalProducerQueue.end()) {
      cachedQueueIndex = std::distance(_externalProducerQueue.begin(), entry);
      return entry;
    }

    if (_externalProducerQueue.size() == _activeProducers) {
      return std::unexpected(
          std::format("No producers can be registered for this event queue[{}]",
                      _queueName, _maxProducerThreads));
    }

    auto targetIndex = _activeProducers.fetch_add(1, std::memory_order_relaxed);
    if (targetIndex >= _externalProducerQueue.size()) {
      _activeProducers.fetch_sub(1, std::memory_order_relaxed);
      return std::unexpected(
          std::format("No producers can be registered for this event queue[{}]",
                      _queueName, _maxProducerThreads));
    }
    _externalProducerQueue[targetIndex].threadId = currentThreadId;
    cachedQueueIndex = targetIndex;
    return _externalProducerQueue.begin() + targetIndex;
  }

  // Public interface implementation

  Expected postAsyncAction(const AsyncCallableT &action) override {
    return postAsyncAction<AsyncCallableT>(AsyncCallableT{action});
  }

  Expected postAction(const CallableT &action) override {
    return postAction<CallableT>(CallableT{action});
  }

  Expected dispatchAction(const CallableT &action) override {
    return dispatchAction<CallableT>(CallableT{action});
  }

  Expected postPrecisionTimedAction(TimePoint timePoint,
                                    const CallableT &action) override {
    return postPrecisionTimedAction<CallableT>(timePoint, CallableT{action});
  }

  Expected postIdleTimedAction(TimePoint timePoint,
                               const CallableT &action) override {
    return postIdleTimedAction<CallableT>(timePoint, CallableT{action});
  }

  // TODO: Put members in order of use in poll cycle to have better
  // cache locality

  TimedEventQueue _precisionTimedEvents{};
  TimedEventQueue _idleTimedEvents{};
  LocalAsyncQueue _localEventQueue{};
  EndpointEventPollMgrT &_endpointEventPollMgr;
  ClockT _clock;
  std::uint32_t _maxProducerThreads;
  ActiveThreadId _activeThreadId{};
  std::atomic<bool> _isActive{false};
  std::atomic<size_t> _activeProducers{0};
  std::chrono::microseconds _inActivitySleepDuration;
  std::shared_ptr<PayloadPool<PayloadSize, MaxProducerQueueSize>> _payloads =
      std::make_shared<PayloadPool<PayloadSize, MaxProducerQueueSize>>();
  std::optional<PostEntry> _preparedEntry{};
};

} // namespace medici::event_queue