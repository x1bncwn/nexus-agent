// messagequeue.h
#ifndef MESSAGEQUEUE_H
#define MESSAGEQUEUE_H

#include <sys/eventfd.h>
#include <unistd.h>

#include <any>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>
#include <typeindex>
#include <typeinfo>
#include <vector>

// Simple debug logging macro - define DEBUG_MESSAGEQUEUE to enable
#ifdef DEBUG_MESSAGEQUEUE
static std::mutex mq_log_mutex;
#define MQ_LOG(msg) do { \
    std::lock_guard<std::mutex> lock(mq_log_mutex); \
    std::cout << "[MQ] " << __FUNCTION__ << ":" << __LINE__ << " " << msg << " (thread: " << std::this_thread::get_id() << ")\n"; \
    std::cout.flush(); \
} while(0)
#else
#define MQ_LOG(msg) do {} while(0)
#endif

namespace concurrency {

/**
 * Opaque thread identifier
 * Used to target messages to specific threads
 */
struct Tid {
  std::thread::id id; // Underlying system thread ID

  /**
   * Default constructor - creates invalid Tid
   */
  Tid() : id() { MQ_LOG("Tid() default constructor"); }

  /**
   * Construct from system thread ID
   * @param t System thread ID
   */
  Tid(std::thread::id t) : id(t) { MQ_LOG("Tid(" << t << ")"); }

  /**
   * Equality comparison
   */
  bool operator==(const Tid &other) const {
    bool result = id == other.id;
    MQ_LOG("operator== " << id << " vs " << other.id << " = " << result);
    return result;
  }

  /**
   * Inequality comparison
   */
  bool operator!=(const Tid &other) const {
    bool result = id != other.id;
    MQ_LOG("operator!= " << id << " vs " << other.id << " = " << result);
    return result;
  }

  /**
   * Less-than comparison for sorting and map keys
   *
   * Required for using Tid as a key in ordered containers.
   * Delegates to the underlying std::thread::id comparison.
   *
   * @param other The Tid to compare against
   * @return true if this Tid's id is less than other's id
   */
  bool operator<(const Tid &other) const {
    bool result = id < other.id;
    MQ_LOG("operator< " << id << " vs " << other.id << " = " << result);
    return result;
  }

  /**
   * Convert to string representation for debugging
   * @return String representation of the thread ID
   */
  std::string toString() const {
    std::ostringstream oss;
    oss << id;
    MQ_LOG("toString() = " << oss.str());
    return oss.str();
  }
};

// Forward declaration
class MessageQueue;

/**
 * Type-erased message container using std::any
 * Stores any type along with its type information for safe retrieval
 */
struct Message {
  std::any data;        // The actual message data
  std::type_index type; // Runtime type information

  /**
   * Construct a message from any type
   * @tparam T The message type
   * @param value The message value
   */
  template <typename T>
  Message(T &&value)
      : data(std::forward<T>(value)), type(typeid(std::decay_t<T>)) {
    MQ_LOG("Message created with type: " << type.name());
  }

  /**
   * Check if the message contains a specific type
   * @tparam T The type to check for
   * @return true if message contains type T
   */
  template <typename T> bool is() const {
    bool result = type == typeid(T);
    MQ_LOG("is<" << typeid(T).name() << ">() = " << result
                 << " (actual type: " << type.name() << ")");
    return result;
  }

  /**
   * Get the message data as type T
   * @tparam T The type to cast to
   * @return Reference to the contained data
   * @throws std::bad_any_cast if type mismatch
   */
  template <typename T> T &get() {
    MQ_LOG("get<" << typeid(T).name() << ">()");
    return *std::any_cast<T>(&data);
  }
};

/**
 * Templated message queue with per-thread mailboxes
 *
 * Implements a concurrent messaging system where each thread
 * has its own private mailbox. Threads can send messages to any other
 * thread's mailbox using the target thread's Tid.
 *
 * This version uses std::any for type-safe, type-erased message passing.
 *
 * Features:
 * - Type-safe message passing (can send any type)
 * - Blocking receive (waits indefinitely for message)
 * - Non-blocking poll with receiveTimeout(0, msg)
 * - Thread spawning with automatic mailbox creation for child
 * - Owner tracking (who spawned each thread)
 * - Proper cleanup when threads exit
 */
class MessageQueue {
private:
  /**
   * Internal mailbox structure for a single thread
   * Contains the message queue and synchronization primitives
   */
  struct Mailbox {
    std::queue<Message> messages;     // Queue of type-erased messages
    std::mutex mutex;                 // Mutex for this mailbox
    std::condition_variable cond;     // For blocking receives
    std::atomic<bool> stopped{false}; // Flag to wake up waiters during shutdown
    Tid owner;                        // Who spawned this thread
    // FD wake channel (event-driven dispatch, 2026-09-24): send() posts a
    // byte here in ADDITION to the condvar notify, so the agent worker can
    // block inside ONE fd wait (curl_multi_wait) covering mailbox + curl
    // sockets + job pipes — no polling loops anywhere. drainEvent() is
    // called by the event loop after it notices readability; the byte is
    // level-triggered bookkeeping, NOT the message.
    int eventFd = -1;

    Mailbox() {
      eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      MQ_LOG("Mailbox created");
    }

    ~Mailbox() {
      MQ_LOG("Mailbox destroyed, " << messages.size() << " messages left");
      if (eventFd >= 0) {
        close(eventFd);
        eventFd = -1;
      }
    }

    // Post the wake byte (after enqueue + notify). EAGAIN (counter full)
    // is fine: a pending byte already guarantees a wake.
    void postEvent() {
      if (eventFd >= 0) {
        uint64_t one = 1;
        ssize_t w = write(eventFd, &one, sizeof(one));
        (void)w;
      }
    }

    // Consume the wake byte (non-blocking; the queue itself is re-checked
    // under the mutex by tryReceive, so the byte is only a doorbell).
    void drainEvent() {
      if (eventFd >= 0) {
        uint64_t val = 0;
        ssize_t r = read(eventFd, &val, sizeof(val));
        (void)r;
      }
    }
  };

  // Map of thread ID -> mailbox (one per thread)
  std::map<std::thread::id, std::shared_ptr<Mailbox>> mailboxes;

  // Mutex to protect the mailbox map (global lock)
  std::mutex globalMutex;

  // Private constructor
  MessageQueue() { MQ_LOG("MessageQueue singleton created"); }

public:
  // Delete copy constructor and assignment to enforce singleton
  MessageQueue(const MessageQueue &) = delete;
  MessageQueue &operator=(const MessageQueue &) = delete;

  /**
   * Get the singleton instance
   */
  static MessageQueue &instance() {
    static MessageQueue queue;
    MQ_LOG("instance() called");
    return queue;
  }

  /**
   * Get the current thread's Tid (creates mailbox if needed)
   */
  Tid getTid() {
    Tid tid(std::this_thread::get_id());
    MQ_LOG("getTid() = " << tid.id);
    create(tid);
    return tid;
  }

  /**
   * Helper to get a mailbox with thread-safety
   * Returns nullptr if mailbox doesn't exist
   */
  std::shared_ptr<Mailbox> getMailbox(Tid tid) {
    MQ_LOG("getMailbox(" << tid.id << ")");
    std::lock_guard<std::mutex> lock(globalMutex);
    auto it = mailboxes.find(tid.id);
    if (it != mailboxes.end()) {
      MQ_LOG("mailbox found, owner: " << it->second->owner.id
                                      << ", queue size: "
                                      << it->second->messages.size());
      return it->second;
    }
    MQ_LOG("mailbox NOT FOUND for thread " << tid.id);
    return nullptr;
  }

  /**
   * Helper to get current thread's mailbox
   */
  std::shared_ptr<Mailbox> getCurrentMailbox() {
    MQ_LOG("getCurrentMailbox()");
    return getMailbox(Tid(std::this_thread::get_id()));
  }

  /**
   * Spawn a new thread with its own mailbox
   *
   * Creates a new thread and automatically creates a mailbox for it.
   * The mailbox is automatically cleaned up when the thread exits.
   *
   * @tparam F Callable type (function, lambda, etc.)
   * @tparam Args Argument types for the callable
   * @param func The function to execute in the new thread
   * @param args Arguments to pass to the function
   * @return Tid of the newly created thread
   */
  template <typename F, typename... Args>
  std::pair<Tid, std::thread>  spawn(F &&func, Args &&...args) {
    Tid spawnerTid = getTid();
    MQ_LOG("spawn() called by thread " << spawnerTid.id);

    // Create a promise to get the thread's ID once it starts
    auto idPromise = std::make_shared<std::promise<std::thread::id>>();
    auto idFuture = idPromise->get_future();

    auto bound = [this, spawnerTid, func = std::forward<F>(func), args...,
                  idPromise]() mutable {
      // Get this thread's ID
      Tid tid(std::this_thread::get_id());
      MQ_LOG("spawned thread starting: " << tid.id);

      // Create mailbox for this thread — BEFORE the promise that releases
      // the parent ✓.
      //
      // WHY THE ORDER MATTERS (the 2026-12-11 lost-wakeup race ✓): the
      // parent returns from spawn() the moment the promise is fulfilled ✓,
      // and it then sends to the child's mailbox ✓. If the mailbox does not
      // exist yet ✓, `send()` finds no mailbox ✓ and **DROPS the message**
      // ✓ (silently ✓ — it returns false ✓ and the caller usually ignores
      // it ✓). The prompt never arrived ✓ → the worker waited forever ✓ →
      // the turn never started ✓ ("requests=0, busy edges=0" ✓ — the
      // steer_rearm flake ✓).
      //
      // The window was not theoretical: `create()` takes the queue's GLOBAL
      // mutex ✓, so under contention (a parallel build ✓) the child could
      // sit in that window for a long time ✓ — measured: **54% of the
      // sends were dropped** ✓ in a 9,000-round stress run ✓.
      //
      // THE CONTRACT: after spawn() returns ✓, the child's mailbox EXISTS
      // ✓ and a send() can never be lost ✓. The pin:
      // `tests/test_steer_rearm.cpp` (the mailbox-admission contract ✓).
      this->create(tid, spawnerTid);
      MQ_LOG("spawned thread created mailbox, owner: " << spawnerTid.id);

      // Fulfill the promise with our thread ID (the mailbox now exists ✓)
      idPromise->set_value(tid.id);

      // Execute the user's function
      MQ_LOG("spawned thread executing user function");
      func(args...);
      MQ_LOG("spawned thread user function completed");

      // Thread is exiting - clean up mailbox
      // First, mark it as stopped to wake up any waiters
      this->stop(tid);

      // Then remove it from the map
      {
        std::lock_guard<std::mutex> lock(globalMutex);
        mailboxes.erase(tid.id);
      }
      MQ_LOG("spawned thread exiting, mailbox removed");
    };

    // Create the thread
    std::thread t(std::move(bound));

    // Wait for the thread to start and get its ID
    std::thread::id threadId = idFuture.get();
    Tid tid(threadId);
    MQ_LOG("spawn() created thread with id: " << threadId);

    // Detach the thread
    //t.detach();

    return {tid, std::move(t)};
  }

  /**
   * Send a message to a specific thread
   *
   * Uses std::any for type-erased, type-safe storage.
   *
   * @tparam U Type of message to send
   * @param tid Target thread identifier
   * @param msg Message to send
   * @return true if message was sent, false if target thread doesn't exist
   */
  template <typename U> bool send(Tid tid, const U &msg) {
    MQ_LOG("send(const) to " << tid.id << ", type: " << typeid(U).name());
    auto mailbox = getMailbox(tid);
    if (!mailbox) {
      MQ_LOG("send FAILED - target thread mailbox doesn't exist");
      return false; // Thread doesn't exist anymore
    }

    {
      std::lock_guard<std::mutex> lock(mailbox->mutex);
      mailbox->messages.emplace(msg);
      MQ_LOG("message queued, new size: " << mailbox->messages.size());
    }
    mailbox->cond.notify_one();
    mailbox->postEvent();  // fd doorbell for the event-driven dispatch loop
    MQ_LOG("send successful, receiver notified");
    return true;
  }

  /**
   * Send a message to a specific thread (move version)
   *
   * @tparam U Type of message to send
   * @param tid Target thread identifier
   * @param msg Message to send (will be moved)
   * @return true if message was sent, false if target thread doesn't exist
   */
  template <typename U> bool send(Tid tid, U &&msg) {
    MQ_LOG("send(move) to " << tid.id << ", type: " << typeid(U).name());
    auto mailbox = getMailbox(tid);
    if (!mailbox) {
      MQ_LOG("send FAILED - target thread mailbox doesn't exist");
      return false; // Thread doesn't exist anymore
    }

    {
      std::lock_guard<std::mutex> lock(mailbox->mutex);
      mailbox->messages.emplace(std::forward<U>(msg));
      MQ_LOG("message queued, new size: " << mailbox->messages.size());
    }
    mailbox->cond.notify_one();
    mailbox->postEvent();  // fd doorbell for the event-driven dispatch loop
    MQ_LOG("send successful, receiver notified");
    return true;
  }

  /**
   * Get the owner of a spawned thread
   *
   * @param tid Target thread identifier
   * @return Tid of the owner thread, or invalid Tid if not found
   */
  Tid ownerOf(Tid tid) {
    MQ_LOG("ownerOf(" << tid.id << ")");
    auto mailbox = getMailbox(tid);
    if (!mailbox) {
      MQ_LOG("ownerOf - thread not found, returning invalid Tid");
      return Tid();
    }
    MQ_LOG("ownerOf - owner is: " << mailbox->owner.id);
    return mailbox->owner;
  }

  /**
   * Receive a message of expected type
   *
   * Waits indefinitely for a message and tries to interpret it as type U.
   *
   * @tparam U Expected type
   * @param msg Reference to store the received message
   * @return true if message received and type matches, false otherwise
   */
  template <typename U> bool receive(U &msg) {
    MQ_LOG("receive() blocking, expected type: " << typeid(U).name());
    auto mailbox = getCurrentMailbox();
    if (!mailbox) {
      MQ_LOG("receive FAILED - current thread has no mailbox");
      return false; // This thread doesn't have a mailbox
    }

    std::unique_lock<std::mutex> lock(mailbox->mutex);

    // Wait indefinitely for a message
    MQ_LOG("waiting for message...");
    mailbox->cond.wait(lock, [&] {
      bool hasMessages = !mailbox->messages.empty();
      if (hasMessages)
        MQ_LOG("woke up - has messages");
      if (mailbox->stopped)
        MQ_LOG("woke up - mailbox stopped");
      return hasMessages || mailbox->stopped;
    });

    // Check if we were stopped during wait - but still process pending messages first
    if (mailbox->stopped && mailbox->messages.empty()) {
      MQ_LOG("receive - mailbox stopped and queue empty, returning false");
      return false;
    }

    if (mailbox->messages.empty()) {
      MQ_LOG("receive - no messages after wait (spurious wakeup?)");
      return false;
    }

    Message &message = mailbox->messages.front();
    MQ_LOG("got message, type: " << message.type.name());

    // Check if the message is of the expected type
    if (!message.is<U>()) {
      MQ_LOG("message type mismatch, discarding");
      mailbox->messages.pop(); // Wrong type, discard
      return false;
    }

    msg = message.get<U>();
    mailbox->messages.pop();
    MQ_LOG("message received successfully, remaining: "
           << mailbox->messages.size());

    return true;
  }

  /**
   * NON-WAITING receive: consume one message if the queue holds one.
   * This is NOT a poll loop primitive — the event-driven dispatch loop
   * calls it only AFTER its single blocking fd wait reported the mailbox
   * doorbell readable (or another wake reason), so the queue is expected
   * to be non-empty. Returns false without waiting when empty or stopped.
   */
  template <typename U> bool tryReceive(U &msg) {
    auto mailbox = getCurrentMailbox();
    if (!mailbox) return false;
    std::lock_guard<std::mutex> lock(mailbox->mutex);
    if (mailbox->messages.empty()) return false;
    Message &message = mailbox->messages.front();
    if (!message.is<U>()) {
      mailbox->messages.pop();  // wrong type, discard (legacy semantics)
      return false;
    }
    msg = message.get<U>();
    mailbox->messages.pop();
    return true;
  }

  /**
   * The current thread's mailbox doorbell fd (event-driven dispatch: one
   * blocking wait covers this + curl sockets + job pipes). -1 when the
   * thread has no mailbox or eventfd was unavailable.
   */
  static int currentEventFd() {
    auto mb = MessageQueue::instance().getCurrentMailbox();
    return mb ? mb->eventFd : -1;
  }

  /**
   * Consume the doorbell byte for this thread's mailbox (call after the
   * fd wait reported it readable, before draining messages).
   */
  static void drainCurrentEvent() {
    auto mb = MessageQueue::instance().getCurrentMailbox();
    if (mb) mb->drainEvent();
  }

  /**
   * Receive a message of expected type with timeout
   *
   * Checks for a message and tries to interpret it as type U.
   * Behavior depends on timeoutMs:
   * - <= 0 : non-blocking poll (check once, return immediately)
   * - > 0  : wait up to timeoutMs milliseconds
   *
   * @tparam U Expected type
   * @param timeoutMs Timeout in milliseconds (<=0 for non-blocking poll)
   * @param msg Reference to store the received message
   * @return true if message received and type matches, false otherwise
   */
  template <typename U> bool receiveTimeout(int timeoutMs, U &msg) {
    MQ_LOG("receiveTimeout(" << timeoutMs
                             << "ms), expected type: " << typeid(U).name());
    auto mailbox = getCurrentMailbox();
    if (!mailbox) {
      MQ_LOG("receiveTimeout FAILED - current thread has no mailbox");
      return false; // This thread doesn't have a mailbox
    }

    std::unique_lock<std::mutex> lock(mailbox->mutex);

    if (timeoutMs <= 0) {
      // Non-blocking poll - check once and return immediately
      MQ_LOG("non-blocking poll");
      if (mailbox->messages.empty()) {
        MQ_LOG("no messages");
        return false;
      }
    } else {
      // Wait with timeout
      MQ_LOG("waiting for up to " << timeoutMs << "ms");
      if (!mailbox->cond.wait_for(
              lock, std::chrono::milliseconds(timeoutMs), [&] {
                bool hasMessages = !mailbox->messages.empty();
                if (hasMessages)
                  MQ_LOG("woke up - has messages");
                if (mailbox->stopped)
                  MQ_LOG("woke up - mailbox stopped");
                return hasMessages || mailbox->stopped;
              })) {
        MQ_LOG("timeout occurred");
        return false; // Timeout occurred
      }
    }

    // Check if we were stopped during wait
    if (mailbox->stopped) {
      MQ_LOG("receiveTimeout - mailbox stopped");
      return false;
    }

    if (mailbox->messages.empty()) {
      MQ_LOG("receiveTimeout - no messages");
      return false;
    }

    Message &message = mailbox->messages.front();
    MQ_LOG("got message, type: " << message.type.name());

    // Check if the message is of the expected type
    if (!message.is<U>()) {
      MQ_LOG("message type mismatch, discarding");
      mailbox->messages.pop(); // Wrong type, discard
      return false;
    }

    msg = message.get<U>();
    mailbox->messages.pop();
    MQ_LOG("message received successfully, remaining: "
           << mailbox->messages.size());

    return true;
  }

  /**
   * Create a mailbox for the specified thread
   *
   * @param tid Target thread identifier
   * @param ownerTid The thread that owns this thread
   */
  void create(Tid tid, Tid ownerTid = Tid()) {
    MQ_LOG("create(" << tid.id << ", owner: " << ownerTid.id << ")");
    std::lock_guard<std::mutex> lock(globalMutex);
    auto it = mailboxes.find(tid.id);
    if (it == mailboxes.end()) {
      auto mailbox = std::make_shared<Mailbox>();
      mailbox->owner = ownerTid;
      mailboxes[tid.id] = std::move(mailbox);
      MQ_LOG("mailbox created for thread " << tid.id);
    } else {
      MQ_LOG("mailbox already exists for thread " << tid.id);
    }
  }

  /**
   * Remove a thread's mailbox completely
   *
   * Called when a thread exits to free resources.
   * Automatically called by spawned threads.
   *
   * @param tid Target thread identifier
   */
  void remove(Tid tid) {
    MQ_LOG("remove(" << tid.id << ")");
    std::lock_guard<std::mutex> lock(globalMutex);
    auto it = mailboxes.find(tid.id);
    if (it != mailboxes.end()) {
      MQ_LOG("mailbox found, erasing");
      mailboxes.erase(tid.id);
    } else {
      MQ_LOG("mailbox not found");
    }
  }

  /**
   * Stop a thread's mailbox, waking up any waiting receivers
   *
   * Used during shutdown to unblock threads waiting on receive.
   *
   * @param tid Target thread identifier
   */
  void stop(Tid tid) {
    MQ_LOG("stop(" << tid.id << ")");
    auto mailbox = getMailbox(tid);
    if (mailbox) {
      MQ_LOG("stopping mailbox");
      mailbox->stopped = true;
      mailbox->cond.notify_all();
      mailbox->postEvent();  // wake the fd-based event loop for shutdown
    } else {
      MQ_LOG("mailbox not found");
    }
  }

  /**
   * Check if a thread's mailbox exists and is active
   *
   * @param tid Target thread identifier
   * @return true if the thread exists and has a mailbox
   */
  bool exists(Tid tid) {
    bool result = getMailbox(tid) != nullptr;
    MQ_LOG("exists(" << tid.id << ") = " << result);
    return result;
  }

  /**
   * Get the number of pending messages for a thread
   *
   * @param tid Target thread identifier
   * @return Number of messages in the thread's queue
   *
   * Returns 0 if the thread doesn't exist
   */
  size_t size(Tid tid) {
    MQ_LOG("size(" << tid.id << ")");
    auto mailbox = getMailbox(tid);
    if (!mailbox) {
      MQ_LOG("mailbox not found, returning 0");
      return 0;
    }

    std::lock_guard<std::mutex> lock(mailbox->mutex);
    size_t s = mailbox->messages.size();
    MQ_LOG("queue size: " << s);
    return s;
  }

  /**
   * Check if current thread's mailbox is empty
   *
   * @return true if no messages pending for current thread
   */
  bool empty() {
    MQ_LOG("empty()");
    auto mailbox = getCurrentMailbox();
    if (!mailbox) {
      MQ_LOG("no mailbox, returning true");
      return true;
    }

    std::lock_guard<std::mutex> lock(mailbox->mutex);
    bool e = mailbox->messages.empty();
    MQ_LOG("queue empty: " << e);
    return e;
  }

  /**
   * Clear all messages from current thread's mailbox
   */
  void clear() {
    MQ_LOG("clear()");
    auto mailbox = getCurrentMailbox();
    if (!mailbox) {
      MQ_LOG("no mailbox");
      return;
    }

    std::lock_guard<std::mutex> lock(mailbox->mutex);
    [[maybe_unused]] size_t before = mailbox->messages.size();
    while (!mailbox->messages.empty()) {
      mailbox->messages.pop();
    }
    MQ_LOG("cleared " << before << " messages");
  }

  /**
   * Reset the stop flag for a thread's mailbox
   *
   * @param tid Target thread identifier
   */
  void reset(Tid tid) {
    MQ_LOG("reset(" << tid.id << ")");
    auto mailbox = getMailbox(tid);
    if (mailbox) {
      mailbox->stopped = false;
      MQ_LOG("stopped flag reset");
    } else {
      MQ_LOG("mailbox not found");
    }
  }
};

/**
 * Returns the Tid of the currently executing thread
 *
 * Creates a mailbox for executing thread if one doesn't exist.
 * This function must be called before any thread can receive messages.
 *
 * @return Tid of the current thread
 */
inline Tid thisTid() {
  MQ_LOG("thisTid() called");
  return MessageQueue::instance().getTid();
}

/**
 * Send a message to a specific thread
 * @param tid Target thread identifier
 * @param msg Message to send (any type)
 * @return true if message was sent, false if target thread doesn't exist
 */
template <typename T> inline bool send(Tid tid, const T &msg) {
  MQ_LOG("send(const) free function to " << tid.id);
  return MessageQueue::instance().send(tid, msg);
}

/**
 * Send a message to a specific thread (move version)
 * @param tid Target thread identifier
 * @param msg Message to send (any type)
 * @return true if message was sent, false if target thread doesn't exist
 */
template <typename T> inline bool send(Tid tid, T &&msg) {
  MQ_LOG("send(move) free function to " << tid.id);
  return MessageQueue::instance().send(tid, std::move(msg));
}

/**
 * Receive a message of expected type (blocking)
 * @param msg Reference to store the received message
 * @return true if message received and type matches
 */
template <typename T> inline bool receive(T &msg) {
  MQ_LOG("receive() free function");
  return MessageQueue::instance().receive(msg);
}

/**
 * Receive a message of expected type with timeout
 * @param timeoutMs Timeout in milliseconds (<=0 for non-blocking poll)
 * @param msg Reference to store the received message
 * @return true if message received and type matches
 */
template <typename T> inline bool receiveTimeout(int timeoutMs, T &msg) {
  MQ_LOG("receiveTimeout(" << timeoutMs << ") free function");
  return MessageQueue::instance().receiveTimeout(timeoutMs, msg);
}

/**
 * Spawn a new thread with its own mailbox
 * @return Tid of the newly created thread
 */
template <typename F, typename... Args>
inline std::pair<Tid, std::thread> spawn(F &&func, Args &&...args) {
  MQ_LOG("spawn() free function");
  return MessageQueue::instance().spawn(std::forward<F>(func),
                                        std::forward<Args>(args)...);
}

/**
 * Get the owner of a spawned thread
 * @param tid Target thread identifier
 * @return Tid of the owner thread, or invalid Tid if not found
 */
inline Tid ownerOf(Tid tid) {
  MQ_LOG("ownerOf() free function");
  return MessageQueue::instance().ownerOf(tid);
}

/**
 * Check if a thread's mailbox exists
 * @param tid Target thread identifier
 * @return true if the thread exists and has a mailbox
 */
inline bool exists(Tid tid) {
  MQ_LOG("exists() free function");
  return MessageQueue::instance().exists(tid);
}

/**
 * Get the number of pending messages for a thread
 * @param tid Target thread identifier
 * @return Number of messages in the thread's queue
 */
inline size_t size(Tid tid) {
  MQ_LOG("size() free function");
  return MessageQueue::instance().size(tid);
}

/**
 * Check if current thread's mailbox is empty
 * @return true if no messages pending for current thread
 */
inline bool empty() {
  MQ_LOG("empty() free function");
  return MessageQueue::instance().empty();
}

/**
 * Clear all messages from current thread's mailbox
 */
inline void clear() {
  MQ_LOG("clear() free function");
  MessageQueue::instance().clear();
}

/**
 * Remove a thread's mailbox completely
 *
 * Called when a thread exits to free resources.
 * Automatically called by spawned threads.
 *
 * @param tid Target thread identifier
 */
inline void remove(Tid tid) {
  MQ_LOG("remove() free function");
  MessageQueue::instance().remove(tid);
}

/**
 * Stop a thread's mailbox, waking up any waiting receivers
 * @param tid Target thread identifier
 */
inline void stop(Tid tid) {
  MQ_LOG("stop() free function");
  MessageQueue::instance().stop(tid);
}

/**
 * Reset the stop flag for a thread's mailbox
 * @param tid Target thread identifier
 */
inline void reset(Tid tid) {
  MQ_LOG("reset() free function");
  MessageQueue::instance().reset(tid);
}

} // namespace concurrency

#endif // MESSAGEQUEUE_H
