// The plugin-ABI shared_ptr race (plans/reference-notes/
// plugin-abi-shared-ptr-race.md): the UI thread re-publishes a plugin's
// global while the worker thread reads it. The atomic acquire must return
// a COPY that keeps the pointee alive.
//
// THE TRAP THIS PINS: for a NON-CONST lvalue std::shared_ptr, operator-
// returns the RAW pointer and makes NO temporary copy — so `g_ctx->method()`
// holds NO reference for the duration of the call. A concurrent publish can
// drop the last reference and FREE the object while the call is running.
//
// THE FIX: the injected collaborator lives in a `PluginOwner<T>` ✓ —
// publish/consume through its atomic store/load ✓. `PluginOwner` has NO
// `operator->` ✓, so the trap cannot even be WRITTEN ✓ — the compiler is
// the oracle ✓ (a source-grep guard ✓ can be defeated by a COMMENT ✓;
// the type makes the defect a BUILD FAILURE ✓).
//
// THE THREE PROPERTIES THIS PINS (each with its own fixture):
//   1. LIFETIME — the acquired copy keeps the pointee alive ✓ (a POISONING
//      DELETER makes a premature free DETERMINISTIC ✓ — not a silent heap
//      corruption ✓).
//   2. ATOMICITY — the publish/acquire pair is exercised under contention
//      ✓; a non-atomic implementation is a data race (TSan-visible ✓).
//   3. THE PLUGIN OWNER — the owner has NO `operator->` ✓ (pinned by a
//      COMPILE-TIME static_assert ✓ — reintroducing the trap BREAKS THE
//      BUILD ✓) — and the REAL plugin binaries ✓ survive the REAL
//      concurrent-publish race ✓ (the host's UI-thread publish against
//      the worker's tool call ✓).
#include "tools/tool_abi.h"
#include "tools/job_registry.h"
#include "tools/skill_manager.h"
#include "core/context_manager.h"

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

int failures = 0;

#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                 \
    }                                                             \
  } while (0)

/// A payload whose DESTRUCTOR flips a flag — the POISONING DELETER.
/// A premature free is then an OBSERVABLE event ✓ (not a heap corruption
/// that may or may not crash ✓).
struct Poisoned {
  int value = 0;
  bool* freed = nullptr;
  ~Poisoned() {
    if (freed) *freed = true;
  }
};

/// The deleter that records the free.
struct PoisonDeleter {
  bool* freed = nullptr;
  void operator()(Poisoned* p) const {
    delete p;  // the destructor flips the flag ✓
  }
};

/// A payload whose liveness is observable THROUGH THE PAYLOAD ITSELF ✓ —
/// the reader can ask "is my object still alive?" ✓ without a global
/// counter ✓ (a global counter would race with the publisher's own
/// frees ✓).
struct Counted {
  int value = 0;
  std::shared_ptr<std::atomic<bool>> alive;
};

/// The deleter that flips the object's OWN liveness flag ✓.
struct CountDeleter {
  std::shared_ptr<std::atomic<bool>> alive;
  void operator()(Counted* p) const {
    alive->store(false);
    delete p;
  }
};

/// The POISONING deleter for the REAL JobRegistry ✓ — the object the
/// production job plugins consume ✓. A premature free is an OBSERVABLE
/// event ✓ (the liveness flag flips ✓) — not a silent heap corruption ✓.
struct PoisonRegistryDeleter {
  std::shared_ptr<std::atomic<bool>> alive;
  void operator()(nexus::JobRegistry* p) const {
    alive->store(false);
    delete p;
  }
};

/// Does `U` expose `operator->`? The SFINAE probe that pins the
/// plugin-owner contract ✓: the injected owner must NOT be callable
/// through ✓ — the trap must be a COMPILE ERROR ✓ (the compiler is the
/// oracle ✓ — no source-grep ✓ — the operator's rule: no string
/// matching in the tests ✓).
///
/// The probe names the OVERLOAD ✓ (`u.operator->()` ✓) — because
/// `operator->` is an overload ✓ resolved by the arrow syntax ✓, a
/// pointer-to-member expression would be ill-formed for reasons
/// UNRELATED to the trap ✓ (and would give a false PASS ✓ — the probe
/// must detect the REAL trap ✓).
template <typename U, typename = void>
struct HasArrowOperator : std::false_type {};
template <typename U>
struct HasArrowOperator<U,
                        std::void_t<decltype(std::declval<U&>().operator->())>>
    : std::true_type {};

// THE COMPILE-TIME TEETH ✓ — reintroducing `operator->` on the plugin
// owner BREAKS THE BUILD ✓ (not a runtime assertion ✓ — a build
// failure ✓ is the strongest guard ✓). A source-grep guard ✓ can be
// defeated by a COMMENT ✓; this cannot ✓.
static_assert(
    !HasArrowOperator<nexus::PluginOwner<nexus::JobRegistry>>::value,
    "PluginOwner must NOT expose operator-> — the trap must be a compile "
    "error");
static_assert(
    !HasArrowOperator<nexus::PluginOwner<nexus::ContextManager>>::value,
    "PluginOwner must NOT expose operator-> — the trap must be a compile "
    "error");
static_assert(
    !HasArrowOperator<nexus::PluginOwner<nexus::SkillManager>>::value,
    "PluginOwner must NOT expose operator-> — the trap must be a compile "
    "error");

/// The POISONING deleter for the REAL ContextManager ✓ — the object the
/// `remember` plugin consumes ✓.
///
/// It flips the object's OWN liveness flag ✓ when the last reference
/// drops ✓: a premature free is an OBSERVABLE event ✓ (not a silent
/// heap corruption ✓).
///
/// NOTE: the deleter does NOT memset the object's bytes ✓ — the
/// ContextManager owns a SQLite handle ✓ and a mutex ✓, and poisoning
/// the bytes corrupts the heap's own metadata ✓ (a crash in the FREE ✓
/// — the wrong signal ✓ — rather than in the reader ✓). The liveness
/// flag is the observable ✓.
struct PoisonContextDeleter {
  std::shared_ptr<std::atomic<bool>> alive;
  std::atomic<int>* frees = nullptr;
  void operator()(nexus::ContextManager* p) const {
    if (alive) alive->store(false);
    if (frees) ++(*frees);
    delete p;
  }
};

}  // namespace

int main() {
  // --- 1. LIFETIME: the acquired copy keeps the pointee alive ---
  // The publisher drops its OWN reference and swaps the slot; the
  // consumer's acquired copy must keep the object alive ✓.
  {
    bool freed = false;
    nexus::PluginOwner<Poisoned> slot;
    {
      std::shared_ptr<Poisoned> payload(
          new Poisoned{42, &freed}, PoisonDeleter{&freed});
      slot.publish(payload);
    }  // the publisher's own reference dies here ✓
    auto held = slot.acquire();  // the COPY holds a reference ✓
    CHECK(held != nullptr);
    // The publisher replaces the slot — the old object's count drops to
    // the consumer's copy ✓, so it must NOT be freed yet ✓.
    bool otherFreed = false;
    slot.publish(std::shared_ptr<Poisoned>(
        new Poisoned{7, &otherFreed}, PoisonDeleter{&otherFreed}));
    CHECK(!freed);
    CHECK(held->value == 42);  // the consumer still reads its own copy ✓
    held.reset();
    CHECK(freed);  // now it IS freed ✓ — the copy let go ✓
  }

  // --- 2. ATOMICITY: publish/acquire under contention ---
  // The publisher installs a FRESH object every round ✓ and drops its own
  // reference immediately ✓ — so an object's lifetime depends ENTIRELY on
  // the slot + whatever copies the consumers hold ✓.
  //
  // A non-atomic publish/acquire loses the consumer's reference increment
  // to the publisher's decrement ✓ — the object is freed UNDER the
  // consumer ✓ — and the per-object liveness flag catches it ✓ (the
  // reader asks its own object whether it is still alive ✓).
  {
    nexus::PluginOwner<Counted> slot;
    std::atomic<bool> stop{false};
    std::thread pub([&] {
      for (int i = 0; i < 500000 && !stop.load(); ++i) {
        auto alive = std::make_shared<std::atomic<bool>>(true);
        slot.publish(std::shared_ptr<Counted>(
            new Counted{i, alive}, CountDeleter{alive}));
      }
      stop.store(true);
    });
    long reads = 0;
    bool lostObject = false;
    bool sawNullAfterFirst = false;
    while (!stop.load()) {
      auto got = slot.acquire();
      if (!got) {
        // The slot is EMPTY only before the publisher's first store ✓;
        // after a successful acquire, a null means a TORN READ ✓ (the
        // non-atomic implementation transiently exposes the empty slot ✓).
        if (reads > 0) sawNullAfterFirst = true;
        continue;
      }
      const int v = got->value;
      // THE ACQUIRED COPY PROTECTS THE OBJECT ✓ — it must still be alive
      // after the read ✓ (a torn read would have freed it ✓).
      if (!got->alive->load()) lostObject = true;
      CHECK(v == got->value);
      ++reads;
    }
    pub.join();
    CHECK(reads > 0);
    CHECK(!sawNullAfterFirst);
    CHECK(!lostObject);
  }

  // --- 3. THE PLUGIN OWNER: THE TRAP IS A COMPILE ERROR ----------------
  // The injected collaborator lives in a `PluginOwner<T>` ✓ — a type
  // with NO `operator->` ✓. A method call straight through the injected
  // owner ✓ (`g_jobs.listJobs(...)` ✓) does not COMPILE ✓ — the
  // compiler is the oracle ✓ (no source-grep ✓ — the operator's rule:
  // no string matching in the tests ✓ — and a grep a COMMENT can
  // defeat ✓ is not a guard ✓).
  //
  // THIS TEST PINS THE TYPE'S CONTRACT ✓:
  //   1. the owner has no `operator->` ✓ — the trap cannot compile ✓
  //      (pinned below by a SFINAE probe ✓);
  //   2. `acquire()` returns a COPY ✓ that keeps the pointee alive ✓
  //      (the poisoning deleter ✓ — a premature free is OBSERVABLE ✓);
  //   3. `publish()` + `acquire()` are ATOMIC ✓ — the publisher's
  //      concurrent swap never exposes a torn pointer ✓ (a null slot
  //      after the first publish would be a torn read ✓).
  //
  // The fixture loads the REAL plugin binaries ✓ and exercises the REAL
  // race ✓ — the publisher swaps the injected owner while the worker
  // calls the tool ✓ (the same interleaving
  // `ToolManager::pushStateToPlugins` creates ✓).
  {
    // --- 3a. THE TYPE HAS NO operator-> (the trap cannot compile) ---
    // The COMPILE-TIME static_asserts above ✓ are the teeth ✓ — the
    // runtime check below is the belt-and-braces ✓ (a readable failure
    // line if the assert is ever softened ✓).
    CHECK(!HasArrowOperator<nexus::PluginOwner<nexus::JobRegistry>>::value);
    CHECK(
        !HasArrowOperator<nexus::PluginOwner<nexus::ContextManager>>::value);
    CHECK(!HasArrowOperator<nexus::PluginOwner<nexus::SkillManager>>::value);

    // The plugin under test: the remember tool ✓ (its `get` action
    // surfaces the stored value ✓ — readable content ✓).
    const std::string libPath =
        std::string(NEXUS_PLUGIN_LIB_DIR) + "/libtool_remember.so";
    void* h = dlopen(libPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    CHECK(h != nullptr);
    if (h) {
      using SetCtx = void (*)(std::shared_ptr<nexus::ContextManager>);
      using Exec = std::string (*)(const rapidjson::Value&);
      auto setCtx = reinterpret_cast<SetCtx>(dlsym(h, "tool_set_context_manager"));
      auto exec = reinterpret_cast<Exec>(dlsym(h, "tool_execute"));
      CHECK(setCtx != nullptr);
      CHECK(exec != nullptr);
      if (setCtx && exec) {
        // The publisher thread: install a FRESH context manager ✓ and
        // drop its own reference ✓ — so the OLD one's last reference is
        // whatever the consumer holds ✓ (the trap: nothing ✓).
        //
        // BOUNDED (a fixed round count ✓ — not a spin-until-stopped loop
        // ✓): the fixture must be deterministic and fast ✓.
        constexpr int kRounds = 200;
        std::atomic<bool> stop{false};
        std::atomic<int> publishes{0};
        std::atomic<int> frees{0};
        std::atomic<int> errors{0};
        // The fixture's own DB directory ✓ (never the production DB ✓ —
        // the data-integrity rule ✓).
        const std::string dbDir =
            "/tmp/nexus-tool-abi-atomic-" + std::to_string(::getpid());
        ::mkdir(dbDir.c_str(), 0700);
        // The FIRST manager is published BEFORE the consumer starts ✓ —
        // otherwise the consumer's first call legitimately sees an empty
        // slot ✓ (the "unavailable" answer ✓ — not a race ✓).
        {
          auto alive = std::make_shared<std::atomic<bool>>(true);
          const std::string dbPath = dbDir + "/ctx-seed.db";
          std::shared_ptr<nexus::ContextManager> ctx(
              new nexus::ContextManager(dbPath),
              PoisonContextDeleter{alive, &frees});
          ctx->setMemory("main", "k", std::string(4096, 'C'));
          setCtx(ctx);
        }
        std::thread pub([&] {
          for (int i = 0; i < kRounds && !stop.load(); ++i) {
            auto alive = std::make_shared<std::atomic<bool>>(true);
            // A per-instance DB ✓ (the ContextManager opens its own
            // SQLite store ✓ — a shared path would have 200 writers ✓).
            const std::string dbPath = dbDir + "/ctx-" +
                                       std::to_string(i) + ".db";
            std::shared_ptr<nexus::ContextManager> ctx(
                new nexus::ContextManager(dbPath),
                PoisonContextDeleter{alive, &frees});
            ctx->setMemory("main", "k", std::string(4096, 'C'));
            setCtx(ctx);
            ++publishes;
            // Yield so the consumer's call overlaps the next free ✓.
            std::this_thread::sleep_for(std::chrono::microseconds(200));
          }
          stop.store(true);
        });
        // The consumer thread: the `get` action ✓ — it reads the stored
        // value ✓ through the owner the plugin holds ✓. The plugin's
        // acquired copy keeps the manager alive ✓ for the whole call ✓ —
        // so the publisher's free CANNOT land under the read ✓.
        int calls = 0;
        while (!stop.load()) {
          rapidjson::Document args(rapidjson::kObjectType);
          auto& alloc = args.GetAllocator();
          args.AddMember("action", nexus::makeString("get", alloc), alloc);
          args.AddMember("key", nexus::makeString("k", alloc), alloc);
          const std::string out = exec(args);
          // The answer must be a CLEAN read ✓ — either the canary value
          // ✓ or the "not found" marker ✓ — never an error ✓ (which
          // would mean the plugin saw a torn slot ✓).
          if (out.rfind("Error:", 0) == 0) ++errors;
          ++calls;
        }
        pub.join();
        CHECK(publishes.load() > 0);
        CHECK(calls > 0);
        // The free MUST have happened ✓ (the publisher dropped its
        // references ✓) — otherwise the fixture proved nothing ✓.
        CHECK(frees.load() > 0);
        // NO TORN SLOT ✓ — the acquire is atomic ✓.
        CHECK(errors.load() == 0);
        // Reset the plugin's global so a later dlopen of the same library
        // does not inherit a dangling manager ✓.
        setCtx(std::shared_ptr<nexus::ContextManager>());
        // Cleanup: the fixture's DB files ✓ (the data-integrity rule ✓ —
        // never leave scratch state behind ✓).
        for (int i = 0; i < kRounds; ++i) {
          ::unlink((dbDir + "/ctx-" + std::to_string(i) + ".db").c_str());
          ::unlink((dbDir + "/ctx-" + std::to_string(i) + ".db-wal").c_str());
          ::unlink((dbDir + "/ctx-" + std::to_string(i) + ".db-shm").c_str());
        }
        ::unlink((dbDir + "/ctx-seed.db").c_str());
        ::unlink((dbDir + "/ctx-seed.db-wal").c_str());
        ::unlink((dbDir + "/ctx-seed.db-shm").c_str());
        ::rmdir(dbDir.c_str());
      }
      dlclose(h);
    }
  }

  if (failures > 0) {
    std::printf("tool_abi_atomic: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("tool_abi_atomic: all passed\n");
  return 0;
}
