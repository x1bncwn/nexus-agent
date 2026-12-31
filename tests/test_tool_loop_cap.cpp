// THE TOOL-LOOP CAP (2026-12-12) — the graceful final step (opencode
// parity).
//
// THE DEFECT: `LlamaClient::stepToolCallPending` counted one iteration per
// tool round and, at the cap, REPLACED the model's reply with
// "Error: tool-call loop exhausted maximum iterations (64)". The tool work
// survived (every tool row is durable) but the handoff did not: the operator
// saw an error row and no summary of what was done or what remains.
//
// THE CONTRACT (opencode's max-steps, `packages/core/src/session/runner/
// max-steps.ts` + `runner/llm.ts:261-277`): at the step limit opencode does
// NOT error. It sends ONE final step with the tools DISABLED and the
// max-steps instruction, and the model MUST answer with text only — work
// done, what remains, what to do next.
//
// THE PINS:
//   1. the tool rounds ship the tools catalog; the FINAL request does not;
//   2. the final reply is the model's summary — never an error row;
//   3. the schema carrier (the model writes the native message as text) may
//      still write a tool call in the final step — the call is dropped, the
//      prose is kept;
//   4. a steer that arrives while the final step is in flight is not lost;
//   5. the repeat guard's threshold reminder rides the tool/result event
//      IN-BAND through the engine loop (the engine-level pin for
//      core/repeat_guard.h — the pure suite is test_repeat_guard).
//
// Offline by contract: a loopback fake server on 127.0.0.1, no outbound
// network, its own db_path.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/context_manager.h"
#include "core/json_util.h"
#include "core/llama_client.h"
#include "core/messagequeue.hpp"
#include "core/prompt_request.h"
#include "tools/tool_manager.h"

namespace {

int failures = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

/// A tiny OpenAI-shaped HTTP server: it captures every request body and
/// answers with a NATIVE TOOL CALL while the body carries the tools
/// catalog; the request WITHOUT the catalog (the final step) gets the
/// summary reply.
class FakeServer {
 public:
  ~FakeServer() { stop(); }

  bool start() {
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;
    int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);  // an ephemeral port
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
      return false;
    if (listen(listenFd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
      return false;
    port_ = ntohs(addr.sin_port);
    const int fd = listenFd_;
    th_ = std::thread([this, fd] { serve(fd); });
    return true;
  }

  void stop() {
    stop_.store(true);
    if (listenFd_ >= 0) {
      shutdown(listenFd_, SHUT_RDWR);
      close(listenFd_);
      listenFd_ = -1;
    }
    if (th_.joinable()) th_.join();
  }

  int port() const { return port_; }

  /// The captured request bodies, in order.
  std::vector<std::string> bodies() const {
    std::lock_guard<std::mutex> lk(m_);
    return bodies_;
  }

  int requests() const { return requests_.load(); }

  /// The bodies that did not parse as a JSON object (must stay 0).
  int parseFailures() const { return parseFailures_.load(); }

  /// Did the body carry the tools catalog? (the STRUCTURAL check ✓)
  static bool carriedTools(const std::string& body) {
    rapidjson::Document doc;
    if (!nexus::parseJsonObject(body, doc)) return false;
    return doc.HasMember("tools");
  }

  /// Did the body carry a tool_choice? (the STRUCTURAL check ✓ — the
  /// tool-free final step omits BOTH members ✓: a tool_choice without a
  /// catalog is rejected by some providers ✓).
  static bool carriedToolChoice(const std::string& body) {
    rapidjson::Document doc;
    if (!nexus::parseJsonObject(body, doc)) return false;
    return doc.HasMember("tool_choice");
  }

  /// The schema carrier writes the native assistant message as TEXT ✓ —
  /// the final step's reply then carries a tool call the engine must drop ✓.
  void setSchemaMode(bool on) { schemaMode_.store(on); }

  /// Task 3 (the reasoning mirror): the fake model's thinking channel —
  /// every native reply carries `reasoning_content` with this text ✓.
  void setReasoningText(std::string t) {
    std::lock_guard<std::mutex> lk(m_);
    reasoningText_ = std::move(t);
  }

  /// Park the tool-free request (the steer pin: the steer is queued while
  /// the final step is in flight ✓).
  void parkToolFree(bool on) { parkToolFree_.store(on); }

  bool waitToolFreeSeen(int timeoutMs = 10000) {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                        [this] { return toolFreeSeen_ || stop_.load(); });
  }

  void releaseToolFree() {
    {
      std::lock_guard<std::mutex> lk(m_);
      toolFreeReleased_ = true;
    }
    cv_.notify_all();
  }

 private:
  void serve(int fd) {
    while (!stop_.load()) {
      sockaddr_in peer{};
      socklen_t plen = sizeof(peer);
      const int conn = accept(fd, reinterpret_cast<sockaddr*>(&peer), &plen);
      if (conn < 0) {
        if (stop_.load()) break;
        continue;
      }
      // Read the request (headers + the Content-Length body).
      std::string buf;
      char tmp[4096];
      size_t want = 0;
      while (true) {
        const ssize_t n = recv(conn, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        buf.append(tmp, static_cast<size_t>(n));
        const size_t hdrEnd = buf.find("\r\n\r\n");
        if (hdrEnd != std::string::npos && want == 0) {
          const size_t cl = buf.find("Content-Length:");
          if (cl != std::string::npos)
            want = static_cast<size_t>(
                std::strtoul(buf.c_str() + cl + 15, nullptr, 10));
        }
        if (want && buf.size() >= buf.find("\r\n\r\n") + 4 + want) break;
      }
      std::string body;
      if (want && buf.size() >= buf.find("\r\n\r\n") + 4 + want)
        body = buf.substr(buf.find("\r\n\r\n") + 4, want);
      {
        std::lock_guard<std::mutex> lk(m_);
        bodies_.push_back(body);
      }
      const int reqNo = requests_.fetch_add(1) + 1;

      // THE TOOL-FREE TEST ✓ — the final step's body has NO "tools" MEMBER
      // (the catalog was suppressed) → answer with the summary ✓.
      //
      // THE STRUCTURAL CHECK ✓ — the body is PARSED ✓ and the member is
      // ASKED FOR ✓ (never a text search ✓: a message that happens to
      // contain the word "tools" must not flip the answer ✓).
      bool toolFree = true;
      {
        rapidjson::Document doc;
        std::string err;
        if (!nexus::parseJsonObject(body, doc, &err)) {
          parseFailures_.fetch_add(1);
        } else if (doc.HasMember("tools")) {
          toolFree = false;
        }
      }

      // THE PARK (the steer pin ✓): the tool-free request waits for the
      // test to queue the steer ✓.
      if (toolFree && parkToolFree_.load()) {
        std::unique_lock<std::mutex> lk(m_);
        toolFreeSeen_ = true;
        cv_.notify_all();
        cv_.wait_for(lk, std::chrono::seconds(30),
                     [this] { return toolFreeReleased_ || stop_.load(); });
      }

      // THE REPLY (built with RapidJSON ✓ — no hand-rolled escaping ✓).
      //
      // THE SCHEMA CARRIER ✓: the model writes the native assistant message
      // as TEXT ✓ (the final step's reply still carries a tool call ✓ — the
      // engine drops it ✓ and keeps the prose ✓).
      const std::string prose = "SUMMARY: work done; remaining: none";
      // Every tool-CALL reply carries its own commentary ✓ (the 2026-12-12
      // review's MINOR ✓): the trip-wire round is the request that DETECTS
      // the cap ✓ — its prose must reach the live UI and the durable log
      // exactly like a normal round's ✓. The number is the request's own
      // (1-based ✓): with cap N the trip-wire is "step-<N+1>" ✓.
      const std::string roundProse = "step-" + std::to_string(reqNo);
      const bool schema = schemaMode_.load();
      std::string reasoningText;
      {
        std::lock_guard<std::mutex> lk(m_);
        reasoningText = reasoningText_;
      }
      rapidjson::Document replyDoc;
      replyDoc.SetObject();
      {
        auto& a = replyDoc.GetAllocator();
        replyDoc.AddMember("id", nexus::makeString("chatcmpl-test", a), a);
        replyDoc.AddMember("object", nexus::makeString("chat.completion", a), a);
        replyDoc.AddMember("created", nexus::makeInt64(0), a);
        replyDoc.AddMember("model", nexus::makeString("test", a), a);
        rapidjson::Value choices(rapidjson::kArrayType);
        rapidjson::Value choice(rapidjson::kObjectType);
        choice.AddMember("index", nexus::makeInt(0), a);
        rapidjson::Value message(rapidjson::kObjectType);
        message.AddMember("role", nexus::makeString("assistant", a), a);
        // THE CALL (one native tool call to the virtual tool ✓).
        rapidjson::Value calls(rapidjson::kArrayType);
        rapidjson::Value call(rapidjson::kObjectType);
        call.AddMember("id", nexus::makeString("call_1", a), a);
        call.AddMember("type", nexus::makeString("function", a), a);
        rapidjson::Value fn(rapidjson::kObjectType);
        fn.AddMember("name", nexus::makeString("probe", a), a);
        fn.AddMember("arguments", nexus::makeString("{}", a), a);
        call.AddMember("function", fn, a);
        calls.PushBack(call, a);

        if (schema) {
          // THE NATIVE ASSISTANT MESSAGE, AS TEXT ✓.
          rapidjson::Document inner;
          inner.SetObject();
          {
            auto& ia = inner.GetAllocator();
            inner.AddMember("content",
                            nexus::makeString(toolFree ? prose : roundProse, ia),
                            ia);
            inner.AddMember("tool_calls", calls, ia);
          }
          message.AddMember("content",
                            nexus::makeString(nexus::serializeJson(inner), a), a);
        } else {
          message.AddMember(
              "content",
              nexus::makeString(toolFree ? prose : roundProse, a), a);
          if (!toolFree) message.AddMember("tool_calls", calls, a);
          // THE REASONING CHANNEL ✓ (Task 3) — the native reply carries the
          // model's thinking; the engine must persist it in the typed log.
          if (!reasoningText.empty())
            message.AddMember("reasoning_content",
                              nexus::makeString(reasoningText, a), a);
        }
        choice.AddMember("message", message, a);
        choice.AddMember("finish_reason",
                         nexus::makeString(toolFree ? "stop" : "tool_calls", a),
                         a);
        choices.PushBack(choice, a);
        replyDoc.AddMember("choices", choices, a);
        rapidjson::Value usage(rapidjson::kObjectType);
        usage.AddMember("prompt_tokens", nexus::makeInt(10), a);
        usage.AddMember("completion_tokens", nexus::makeInt(5), a);
        usage.AddMember("total_tokens", nexus::makeInt(15), a);
        replyDoc.AddMember("usage", usage, a);
      }
      const std::string payload = nexus::serializeJson(replyDoc);
      std::string head = "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: " +
                         std::to_string(payload.size()) +
                         "\r\nConnection: close\r\n\r\n";
      const std::string out = head + payload;
      size_t sent = 0;
      while (sent < out.size()) {
        const ssize_t w = send(conn, out.data() + sent, out.size() - sent, 0);
        if (w <= 0) break;
        sent += static_cast<size_t>(w);
      }
      close(conn);
    }
  }

  int listenFd_ = -1;
  int port_ = 0;
  std::atomic<int> requests_{0};
  std::atomic<int> parseFailures_{0};
  std::atomic<bool> schemaMode_{false};
  std::atomic<bool> parkToolFree_{false};
  std::string reasoningText_;  // guarded by m_ (setReasoningText)
  bool toolFreeSeen_ = false;
  bool toolFreeReleased_ = false;
  std::atomic<bool> stop_{false};
  mutable std::mutex m_;
  std::condition_variable cv_;
  std::vector<std::string> bodies_;
  std::thread th_;
};

/// The harness: the client, its worker, and the reply capture.
struct Harness {
  std::unique_ptr<FakeServer> server;
  std::shared_ptr<nexus::ContextManager> ctx;
  std::shared_ptr<nexus::ToolManager> tools;
  std::unique_ptr<nexus::LlamaClient> client;
  std::atomic<bool> running{true};
  std::thread worker;
  std::mutex replyM;
  std::string finalReply;
  std::vector<std::string> replies;  // every replySink emit ✓ (in order ✓)
  bool gotReply = false;

  ~Harness() { shutdown(); }

  bool start(int maxToolIterations, bool schemaCarrier = false) {
    server = std::make_unique<FakeServer>();
    if (!server->start()) return false;
    const std::string db = "/tmp/opencode/nx-tool-loop-cap-" +
                           std::to_string(::getpid()) + ".db";
    std::remove(db.c_str());
    ctx = std::make_shared<nexus::ContextManager>(db);
    ctx->touchSession("s-cap");

    tools = std::make_shared<nexus::ToolManager>();
    // THE VIRTUAL TOOL ✓ — the engine needs a catalog (a request with no
    // tools can never carry a call ✓) and an executable ✓.
    rapidjson::Document schema;
    schema.SetObject();
    {
      auto& a = schema.GetAllocator();
      schema.AddMember("type", nexus::makeString("object", a), a);
      rapidjson::Value props(rapidjson::kObjectType);
      schema.AddMember("properties", props, a);
    }
    const bool reg = tools->registerVirtualTool(
        "probe", "probe", schema,
        [](const rapidjson::Value&) { return std::string("probe ok"); });
    if (!reg) return false;

    client = std::make_unique<nexus::LlamaClient>();
    nexus::LlamaConfig cfg;
    cfg.model = "test/model";
    cfg.stream = false;
    cfg.maxContextTokens = 128000;
    cfg.maxContextTokensSet = true;
    cfg.memoryCapture = false;
    cfg.maxToolIterations = maxToolIterations;
    // THE PROVIDER BLOCK ✓ — the production shape ✓ (the provider carries
    // the carrier selector ✓).
    nexus::Provider provider;
    provider.name = "test";
    provider.apiUrl = "http://127.0.0.1:" + std::to_string(server->port()) +
                      "/v1/chat/completions";
    provider.apiKey = "test";
    provider.model = "test/model";
    provider.toolCallMode = schemaCarrier ? nexus::ToolCallMode::schema
                                          : nexus::ToolCallMode::native;
    provider.sendResponseFormat = true;
    provider.sendTools = true;
    cfg.providers.push_back(provider);
    if (!client->init(cfg)) return false;
    // THE RESPONSE FORMAT ✓ — the schema carrier's one extra field ✓ (the
    // schema file ships the native assistant-message schema ✓).
    if (schemaCarrier) {
      if (!client->loadSchema(std::string(NEXUS_SOURCE_DIR) +
                              "/schemas/default.json"))
        return false;
      client->applySchema("default");
    }
    client->setSessionId("s-cap");
    client->setContextManager(ctx);
    client->setToolManager(tools);
    client->setReplySink([this](const std::string& text) {
      std::lock_guard<std::mutex> lk(replyM);
      finalReply = text;
      replies.push_back(text);
      // THE TURN'S ANSWER ✓ — the per-round prose rides this SAME sink ✓
      // (the trip-wire pin needs those emits ✓), so the wait keys on the
      // final summary, never on a round's commentary ✓.
      if (text == "SUMMARY: work done; remaining: none") gotReply = true;
    });

    // The worker: the mailbox gate (the spawned thread may start before
    // spawn() returns).
    std::mutex gateM;
    std::condition_variable gateCv;
    concurrency::Tid workerTid;
    bool workerHasTid = false;
    auto [spawnTid, thd] = concurrency::spawn([&] {
      concurrency::Tid local;
      {
        std::unique_lock<std::mutex> lk(gateM);
        gateCv.wait(lk, [&] { return workerHasTid; });
        local = workerTid;
      }
      client->processAsyncBatch(local, running, /*kMaxInflight=*/1, {},
                                [&](bool) {});
    });
    {
      std::lock_guard<std::mutex> lk(gateM);
      workerTid = spawnTid;
      workerHasTid = true;
    }
    gateCv.notify_all();
    worker = std::move(thd);
    tid_ = spawnTid;
    return true;
  }

  void shutdown() {
    running.store(false);
    // THE MAILBOX STOP ✓ — the worker is parked in its wait; the run flag
    // alone does not wake it ✓ (the reference test's shutdown ✓).
    concurrency::stop(tid_);
    if (worker.joinable()) worker.join();
    if (server) server->stop();
  }

  /// Send the prompt and wait for the turn's reply (or the timeout).
  bool runTurn(const std::string& prompt, int timeoutMs = 20000) {
    concurrency::send(tid_,
                      nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt,
                                           prompt});
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard<std::mutex> lk(replyM);
        if (gotReply) return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  }

  std::string reply() {
    std::lock_guard<std::mutex> lk(replyM);
    return finalReply;
  }

  concurrency::Tid tid_;
};

/// The TEXT of a logged assistant turn ✓: a plain string content ✓ or the
/// text blocks of the block-array shape ✓. Structural reads only ✓ — the
/// payload is parsed ✓ and the members are ASKED for ✓.
std::string assistantEventText(const nexus::SessionEvent& ev) {
  rapidjson::Document p;
  if (!nexus::parseJsonObject(ev.data, p)) return std::string();
  auto m = p.FindMember("message");
  if (m == p.MemberEnd() || !m->value.IsObject()) return std::string();
  auto c = m->value.FindMember("content");
  if (c == m->value.MemberEnd()) return std::string();
  const rapidjson::Value& v = c->value;
  if (v.IsString()) return std::string(v.GetString(), v.GetStringLength());
  if (!v.IsArray()) return std::string();
  std::string out;
  for (const auto& block : v.GetArray()) {
    if (!block.IsObject()) continue;
    auto t = block.FindMember("type");
    if (t == block.MemberEnd() || !t->value.IsString() ||
        std::string(t->value.GetString(), t->value.GetStringLength()) != "text")
      continue;
    auto x = block.FindMember("text");
    if (x != block.MemberEnd() && x->value.IsString())
      out.append(x->value.GetString(), x->value.GetStringLength());
  }
  return out;
}

/// The CONTENT of a logged tool/result event ✓ (the `message.content`
/// member ✓). Structural read ✓ — the payload is parsed ✓ and the members
/// are asked for ✓.
std::string toolResultContent(const nexus::SessionEvent& ev) {
  rapidjson::Document p;
  if (!nexus::parseJsonObject(ev.data, p)) return std::string();
  auto m = p.FindMember("message");
  if (m == p.MemberEnd() || !m->value.IsObject()) return std::string();
  return nexus::getString(m->value, "content");
}

/// THE CONTRACT ✓ — at the cap the turn ends with the model's SUMMARY ✓
/// (never an error row ✓) and the final request ships NO tools ✓.
void test_final_step_is_tool_free_and_summarizes() {
  Harness h;
  if (!h.start(/*maxToolIterations=*/3)) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  const bool got = h.runTurn("work");
  const auto bodies = h.server->bodies();
  const std::string reply = h.reply();

  std::printf("DIAG: requests=%d bodies=%zu reply=%s\n", h.server->requests(),
              bodies.size(), reply.c_str());
  std::fflush(stdout);

  // 0. Every body parsed as a JSON object (the structural check is sound).
  CHECK(h.server->parseFailures() == 0);

  // 1. The tool rounds shipped the catalog; the final step did not.
  //
  // THE REQUEST COUNT (2026-12-12, a plan correction): the cap counts the
  // tool ROUNDS that EXECUTED — 3 here ✓. The engine learns the model wants
  // a FOURTH tool only when that reply arrives ✓ (the trip-wire request ✓
  // — it still ships the catalog ✓), and only then does it take the
  // tool-free final step ✓. So: 3 tool rounds + 1 trip-wire + 1 final = 5
  // requests ✓, and the LAST one is the tool-free final step ✓.
  CHECK(bodies.size() == 5);
  for (size_t i = 0; i < bodies.size() && i + 1 < bodies.size(); ++i) {
    CHECK(FakeServer::carriedTools(bodies[i]));
    // The tool rounds carry BOTH members ✓ (the catalog and its mode ✓).
    CHECK(FakeServer::carriedToolChoice(bodies[i]));
  }
  if (!bodies.empty()) {
    CHECK(!FakeServer::carriedTools(bodies.back()));
    // THE TOOL-FREE FINAL STEP OMITS BOTH ✓ — a tool_choice without a
    // catalog is rejected by some providers ✓ (the builder's comment ✓).
    CHECK(!FakeServer::carriedToolChoice(bodies.back()));
  }

  // 2. The turn ended with the model's summary — EXACTLY it ✓ (the old
  // behavior put an "Error: tool-call loop exhausted..." row here ✓).
  CHECK(got);
  CHECK(reply == "SUMMARY: work done; remaining: none");

  // 3. THE TRIP-WIRE PROSE ✓ (the 2026-12-12 review's MINOR): the request
  // that DETECTS the cap is a normal reply carrying commentary ✓ — the cap
  // branch used to return early, so the prose was neither painted live ✓
  // nor persisted ✓ and a resumed session (the log replay) disagreed with
  // the live transcript ✓. Cap 3 ⇒ the trip-wire is request 4 ✓.
  {
    bool sawLive = false;
    {
      std::lock_guard<std::mutex> lk(h.replyM);
      for (const auto& r : h.replies)
        if (r == "step-4") sawLive = true;
    }
    CHECK(sawLive);

    bool sawLogged = false;
    for (const auto& ev : h.ctx->getEvents("s-cap"))
      if (ev.type == "assistant/message" &&
          assistantEventText(ev) == "step-4")
        sawLogged = true;
    CHECK(sawLogged);

    // The FINAL REQUEST carries the commentary as the SAME plain message a
    // replay projects ✓ — role + content ONLY ✓ (never an empty tool_calls
    // array ✓) — and it precedes the transient instruction ✓.
    int proseAt = -1, instrAt = -1;
    if (!bodies.empty()) {
      rapidjson::Document body;
      if (nexus::parseJsonObject(bodies.back(), body) &&
          body.HasMember("messages") && body["messages"].IsArray()) {
        const auto& msgs = body["messages"];
        for (rapidjson::SizeType i = 0; i < msgs.Size(); ++i) {
          if (!msgs[i].IsObject()) continue;
          const std::string content = nexus::getString(msgs[i], "content");
          if (nexus::getString(msgs[i], "role") != "assistant") continue;
          if (content == "step-4") {
            proseAt = static_cast<int>(i);
            CHECK(!msgs[i].HasMember("tool_calls"));
            CHECK(msgs[i].MemberCount() == 2);
          }
          // Typed ✓ — the instruction is identified STRUCTURALLY ✓: it
          // is the assistant message carrying NON-EMPTY content that is
          // NOT the trip-wire prose ✓ (the fixture's own string ✓ — the
          // instruction rides LAST ✓). Its WORDING is the product's ✓
          // never pinned ✓ (degraded ✓ — the ordering claim below
          // carries ✓).
          if (!content.empty() && content != "step-4")
            instrAt = static_cast<int>(i);
        }
      }
    }
    CHECK(proseAt >= 0);
    CHECK(instrAt >= 0);
    CHECK(proseAt >= 0 && instrAt >= 0 && proseAt < instrAt);
  }
}

/// REVIEW FOCUS #1 — the SCHEMA CARRIER ✓: the model writes the native
/// assistant message as TEXT ✓, so it can still write a tool call in the
/// final step even though no catalog shipped ✓. The engine MUST drop the
/// call ✓ and keep the prose ✓ — the turn ends normally ✓.
void test_schema_carrier_final_step_drops_the_call() {
  Harness h;
  if (!h.start(/*maxToolIterations=*/2, /*schemaCarrier=*/true)) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  h.server->setSchemaMode(true);
  const bool got = h.runTurn("work");
  const auto bodies = h.server->bodies();
  const std::string reply = h.reply();

  std::printf("DIAG(schema): requests=%d bodies=%zu reply=%s\n",
              h.server->requests(), bodies.size(), reply.c_str());
  std::fflush(stdout);

  CHECK(h.server->parseFailures() == 0);
  CHECK(got);
  // The prose survived; the tool call was dropped ✓.
  CHECK(reply == "SUMMARY: work done; remaining: none");
  // The final request was tool-free ✓ and the earlier ones shipped the
  // catalog ✓.
  CHECK(bodies.size() == 4);
  for (size_t i = 0; i + 1 < bodies.size(); ++i) {
    CHECK(FakeServer::carriedTools(bodies[i]));
    CHECK(FakeServer::carriedToolChoice(bodies[i]));
  }
  if (!bodies.empty()) {
    CHECK(!FakeServer::carriedTools(bodies.back()));
    CHECK(!FakeServer::carriedToolChoice(bodies.back()));
  }
}

/// REVIEW FOCUS #2 — a STEER that arrives while the final step is in
/// flight ✓ must NOT be lost ✓: the close-site drain persists it ✓ and the
/// turn re-arms with it ✓.
void test_steer_during_the_final_step_is_not_lost() {
  Harness h;
  if (!h.start(/*maxToolIterations=*/2)) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  h.server->parkToolFree(true);
  // The prompt goes out; the tool rounds run; the final (tool-free) request
  // parks on the server ✓.
  concurrency::send(h.tid_,
                    nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt,
                                         "work"});
  const bool parked = h.server->waitToolFreeSeen();
  CHECK(parked);
  if (parked) {
    // The steer is queued while the final step is in flight ✓.
    h.client->steer("operator interjection");
    h.server->releaseToolFree();
  }
  // The turn must end: the drain re-arms with the steer ✓ and the
  // tool-free request answers again ✓.
  bool ended = false;
  for (int i = 0; i < 600 && !ended; ++i) {
    {
      std::lock_guard<std::mutex> lk(h.replyM);
      ended = h.gotReply;
    }
    if (!ended) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  const auto bodies = h.server->bodies();
  std::printf("DIAG(steer): requests=%d bodies=%zu ended=%d\n",
              h.server->requests(), bodies.size(), ended ? 1 : 0);
  std::fflush(stdout);

  CHECK(ended);
  // THE STEER WAS PERSISTED ✓ — it rides a request's messages ✓ (the
  // structural check ✓: the body is parsed ✓ and the messages are walked
  // ✓).
  bool steerSeen = false;
  for (const auto& body : bodies) {
    rapidjson::Document doc;
    if (!nexus::parseJsonObject(body, doc)) continue;
    if (!doc.HasMember("messages") || !doc["messages"].IsArray()) continue;
    for (const auto& m : doc["messages"].GetArray()) {
      if (!m.IsObject() || !m.HasMember("content") || !m["content"].IsString())
        continue;
      if (m["content"].GetString() == std::string("operator interjection"))
        steerSeen = true;
    }
  }
  CHECK(steerSeen);
}

}  // namespace

/// Task 3 (the reasoning mirror, 2026-12-26): the typed log's
/// assistant/message events CARRY the reply's reasoning — a streamed or
/// non-streamed round's thinking persists (turn-atomic: one event holds the
/// turn's reasoning + content + calls). The projection lifts it (pinned in
/// test_session_projection); THIS pin is the writer side.
void test_reasoning_persists_in_the_typed_log() {
  Harness h;
  if (!h.start(/*maxToolIterations=*/1)) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  h.server->setReasoningText("The model's thinking.");
  const bool got = h.runTurn("work");
  CHECK(got);

  bool sawReasoning = false;
  int assistantEvents = 0;
  for (const auto& ev : h.ctx->getEvents("s-cap")) {
    if (ev.type != "assistant/message") continue;
    ++assistantEvents;
    rapidjson::Document p;
    if (!nexus::parseJsonObject(ev.data, p)) continue;
    const auto r = p.FindMember("reasoning");
    if (r != p.MemberEnd() && r->value.IsString() &&
        std::string(r->value.GetString(), r->value.GetStringLength()) ==
            "The model's thinking.")
      sawReasoning = true;
  }
  CHECK(assistantEvents > 0);
  CHECK(sawReasoning);
}

/// THE REPEAT GUARD THROUGH THE ENGINE LOOP ✓: the fake model repeats the
/// SAME probe call (name + arguments "{}") on consecutive rounds ✓. The
/// threshold-3 reminder rides the tool/result event IN-BAND ✓. THE ORACLE
/// is the typed log's content sizes ✓: content3 > content1 == content2 ✓ —
/// the first two results are byte-identical ✓ (no reminder before the
/// threshold ✓), the third carries the appended reminder ✓ (the tool's own
/// result stays its prefix ✓ — the guard enriches ✓, never rewrites ✓), and
/// the fourth (count 4 — between thresholds ✓) is silent ✓. The structure is
/// pinned ✓ (sizes + presence of a repeat marker ✓), never the wording ✓.
void test_repeat_guard_reminder_rides_the_engine_loop() {
  Harness h;
  if (!h.start(/*maxToolIterations=*/5)) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  const bool got = h.runTurn("work");
  CHECK(got);

  std::vector<std::string> contents;
  for (const auto& ev : h.ctx->getEvents("s-cap"))
    if (ev.type == "tool/result") contents.push_back(toolResultContent(ev));

  std::printf("DIAG(repeat): results=%zu sizes=", contents.size());
  for (const auto& c : contents) std::printf("%zu ", c.size());
  std::printf("\n");
  std::fflush(stdout);

  // Five identical calls ran (cap 5 ✓ — the turn ends on the cap's final
  // step ✓; the third result is NOT cut by the cap ✓).
  CHECK(contents.size() == 5);
  if (contents.size() < 4) return;

  // THE ORACLE ✓: the first two results are byte-identical ✓; the third is
  // LONGER ✓ (the threshold-3 reminder appended in-band ✓).
  CHECK(contents[0] == contents[1]);
  CHECK(contents[2].size() > contents[0].size());
  // THE IN-BAND APPEND ✓ — the tool's own result stays the prefix ✓.
  CHECK(contents[2].compare(0, contents[0].size(), contents[0]) == 0);
  // THE REMINDER IS PRESENT ✓ — a repeat marker ✓ (the structure, not the
  // exact wording ✓).
  {
    std::string lower = contents[2];
    for (char& ch : lower)
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    CHECK(lower.find("repeat") != std::string::npos);
  }
  // THE EXACT-COUNT SEMANTICS THROUGH THE ENGINE ✓: count 4 sits between
  // the thresholds ✓ — silent ✓ (byte-identical to the first result ✓).
  CHECK(contents[3] == contents[0]);
}

int main() {
  test_final_step_is_tool_free_and_summarizes();
  test_schema_carrier_final_step_drops_the_call();
  test_steer_during_the_final_step_is_not_lost();
  test_reasoning_persists_in_the_typed_log();
  test_repeat_guard_reminder_rides_the_engine_loop();
  if (failures) {
    std::printf("tool_loop_cap: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("tool_loop_cap: all passed\n");
  return 0;
}
