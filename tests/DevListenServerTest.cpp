// Smoke checks for DevListenServer. gtest-free; failed-check count is the
// exit code. Mirrors the style of ProcessTest / ProjectIniTest.
//
// Server is OCTARINE_SHIPPED-gated; this test target builds only when the engine target also
// builds it. Test spawns the server on an ephemeral port, dials in over loopback, and validates
// the hello + ping ops round-trip.

#include "Dev/DevListenServer.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
using io_size_t = int;
using io_ssize_t = int;
constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using socket_t = int;
using io_size_t = std::size_t;
using io_ssize_t = ssize_t;
constexpr socket_t kInvalidSocket = -1;
#endif

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "TestHarness.h"

namespace {
std::atomic<int>& Failures() noexcept {
  constinit static std::atomic<int> failures{0};
  return failures;
}

void Check(const bool cond, const std::string& what) {
  if (cond) {
    std::cout << "  ok   " << what << "\n";
  } else {
    std::cerr << "  FAIL " << what << "\n";
    Failures().fetch_add(1, std::memory_order_relaxed);
  }
}

void CloseSock(socket_t s) {
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

bool WriteAll(socket_t s, const void* in, std::size_t n) {
  const auto* p = static_cast<const char*>(in);
  while (n > 0) {
    const io_ssize_t sent = ::send(s, p, static_cast<io_size_t>(n), 0);
    if (sent <= 0) return false;
    p += sent;
    n -= static_cast<std::size_t>(sent);
  }
  return true;
}

bool ReadAll(socket_t s, void* out, std::size_t n) {
  auto* p = static_cast<char*>(out);
  while (n > 0) {
    const io_ssize_t got = ::recv(s, p, static_cast<io_size_t>(n), 0);
    if (got <= 0) return false;
    p += got;
    n -= static_cast<std::size_t>(got);
  }
  return true;
}

// Sends `op` + body and reads back the raw reply op + body. Returns false on I/O failure.
bool RoundTripRaw(std::uint16_t port, std::uint32_t op, const std::string& body, std::uint32_t& outReplyOp,
                  std::string& outReplyBody) {
  outReplyOp = 0;
  outReplyBody.clear();
  socket_t s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s == kInvalidSocket) {
    Check(false, "RoundTripRaw: socket()");
    return false;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    Check(false, "RoundTripRaw: connect()");
    CloseSock(s);
    return false;
  }

  const std::uint32_t length = 4 + static_cast<std::uint32_t>(body.size());
  if (!WriteAll(s, &length, sizeof(length)) || !WriteAll(s, &op, sizeof(op)) ||
      (body.size() > 0 && !WriteAll(s, body.data(), body.size()))) {
    Check(false, "RoundTripRaw: WriteAll(request)");
    CloseSock(s);
    return false;
  }

  std::uint32_t reply_len = 0;
  if (!ReadAll(s, &reply_len, sizeof(reply_len)) || reply_len < sizeof(std::uint32_t)) {
    Check(false, "RoundTripRaw: ReadAll(reply_len)");
    CloseSock(s);
    return false;
  }
  if (!ReadAll(s, &outReplyOp, sizeof(outReplyOp))) {
    Check(false, "RoundTripRaw: ReadAll(reply_op)");
    CloseSock(s);
    return false;
  }
  const std::uint32_t reply_body_len = reply_len - static_cast<std::uint32_t>(sizeof(std::uint32_t));
  outReplyBody.assign(reply_body_len, '\0');
  if (reply_body_len > 0 && !ReadAll(s, outReplyBody.data(), reply_body_len)) {
    Check(false, "RoundTripRaw: ReadAll(reply_body)");
    CloseSock(s);
    return false;
  }
  CloseSock(s);
  return true;
}

// Sends `op` + body, reads back `op` + body. Returns the reply body (excluding the 4-byte op
// header). Empty on failure (g_failures bumped via Check).
std::string RoundTrip(std::uint16_t port, std::uint32_t op, const std::string& body) {
  std::uint32_t reply_op = 0;
  std::string out;
  if (!RoundTripRaw(port, op, body, reply_op, out)) {
    return {};
  }
  if (reply_op != op) {
    Check(false, "RoundTrip: reply op echoes request");
    return {};
  }
  return out;
}
}  // namespace

OCTARINE_TEST_SUITE(DevListenServerTest) {
  Failures().store(0, std::memory_order_relaxed);
#ifdef _WIN32
  WSADATA wsadata{};
  ::WSAStartup(MAKEWORD(2, 2), &wsadata);
#endif

  using namespace octarine::dev;
  DevListenServer server;
  ServerOptions opts;
  opts.port = 0;  // ephemeral; always binds 127.0.0.1

  Check(server.Start(opts), "Start() on ephemeral port succeeds");
  const std::uint16_t port = server.BoundPort();
  Check(port != 0, "BoundPort() resolves a real port");
  Check(server.IsRunning(), "IsRunning() true after Start");

  {
    const std::string banner = RoundTrip(port, static_cast<std::uint32_t>(OpCode::Hello), {});
    Check(banner == std::string(kHelloBanner), "Hello returns the engine banner");
  }

  {
    // Default-initialized OpCode must be a valid named sentinel (Invalid == 0), and wire frames
    // with Invalid (0) or unknown opcodes must be refused with kErrorReplyOp and empty body.
    const OpCode defaultOp{};
    Check(defaultOp == OpCode::Invalid, "default-initialized OpCode equals OpCode::Invalid");
    Check(static_cast<std::uint32_t>(defaultOp) == 0U, "OpCode::Invalid has numeric value 0");

    std::uint32_t replyOp = 0;
    std::string replyBody;
    Check(RoundTripRaw(port, static_cast<std::uint32_t>(defaultOp), {}, replyOp, replyBody),
          "RoundTripRaw with OpCode::Invalid (0) completes");
    Check(replyOp == kErrorReplyOp && replyBody.empty(), "OpCode::Invalid (0) returns kErrorReplyOp with empty body");

    Check(RoundTripRaw(port, 999U, "ignored", replyOp, replyBody), "RoundTripRaw with unknown opcode 999 completes");
    Check(replyOp == kErrorReplyOp && replyBody.empty(), "unknown opcode 999 returns kErrorReplyOp with empty body");

    // Wire opcodes > 255 whose low byte matches a valid OpCode must still be rejected rather than
    // aliasing the low-byte opcode when narrowed to OpCode (uint8_t).
    const std::uint32_t aliasedHello = 256U + static_cast<std::uint32_t>(OpCode::Hello);
    Check(RoundTripRaw(port, aliasedHello, {}, replyOp, replyBody),
          "RoundTripRaw with high-bit aliased Hello opcode (257) completes");
    Check(replyOp == kErrorReplyOp && replyBody.empty(),
          "high-bit aliased Hello opcode (257) returns kErrorReplyOp without aliasing Hello");

    const std::uint32_t aliasedEval = 256U + static_cast<std::uint32_t>(OpCode::EvalLua);
    Check(RoundTripRaw(port, aliasedEval, "return 1", replyOp, replyBody),
          "RoundTripRaw with high-bit aliased EvalLua opcode (266) completes");
    Check(replyOp == kErrorReplyOp && replyBody.empty(),
          "high-bit aliased EvalLua opcode (266) returns kErrorReplyOp without aliasing EvalLua");
  }

  {
    // 8-byte nonce echoed back unchanged.
    const std::string nonce = "OCTARINE";
    const std::string echo = RoundTrip(port, static_cast<std::uint32_t>(OpCode::Ping), nonce);
    Check(echo == nonce, "Ping echoes the client nonce");
  }

  {
    // Engine-mutating op path: the listener parks the command and blocks; the main thread runs it
    // via Pump() and the reply flows back. The real engine handler touches Registry/sol; here a
    // stand-in upper-cases the body so the cross-thread park -> Pump -> reply handoff is provable
    // without linking the engine. Mirrors how DevListenServer is driven each frame.
    const std::thread::id pumpThreadId = std::this_thread::get_id();
    std::atomic<bool> handlerRan{false};
    server.SetCommandHandler(
        [&](OpCode op, const std::vector<char>& body, std::uint32_t& replyOp, std::string& replyBody) {
          handlerRan.store(true);
          Check(op == OpCode::EvalLua, "handler receives the EvalLua op");
          Check(std::this_thread::get_id() == pumpThreadId, "handler runs on the Pump (main) thread");
          replyOp = static_cast<std::uint32_t>(op);
          std::string out(1, '\1');  // ok = 1
          for (const char c : body) out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
          replyBody = out;
        });

    std::string reply;
    std::atomic<bool> done{false};
    std::thread client([&]() {
      reply = RoundTrip(port, static_cast<std::uint32_t>(OpCode::EvalLua), "ping-cmd");
      done.store(true);
    });
    // Drive Pump() on this (main) thread until the parked command is serviced and the client's
    // round-trip completes. Bounded so a regression can't hang the suite.
    for (int i = 0; i < 400 && !done.load(); ++i) {
      server.Pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    client.join();

    Check(handlerRan.load(), "command handler executed via Pump()");
    Check(!reply.empty() && reply[0] == '\1', "EvalLua reply signals ok");
    Check(reply.substr(1) == "PING-CMD", "EvalLua reply carries the handler-transformed body");
  }

  {
    const std::thread::id pumpThreadId = std::this_thread::get_id();
    std::atomic<bool> captureRan{false};
    server.SetCommandHandler(
        [&](OpCode op, const std::vector<char>& body, std::uint32_t& replyOp, std::string& replyBody) {
          captureRan.store(true);
          Check(op == OpCode::Capture, "handler receives the Capture op");
          Check(std::this_thread::get_id() == pumpThreadId, "Capture handler runs on the Pump (main) thread");
          replyOp = static_cast<std::uint32_t>(op);
          replyBody = std::string(1, '\1') + std::string(body.begin(), body.end());
        });

    std::string reply;
    std::atomic<bool> done{false};
    std::thread client([&]() {
      reply = RoundTrip(port, static_cast<std::uint32_t>(OpCode::Capture), "/tmp/frame.png");
      done.store(true);
    });
    for (int i = 0; i < 400 && !done.load(); ++i) {
      server.Pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    client.join();

    Check(captureRan.load(), "Capture handler executed via Pump()");
    Check(!reply.empty() && reply[0] == '\1', "Capture reply signals ok");
    Check(reply.size() > 1 && reply.substr(1) == "/tmp/frame.png", "Capture reply echoes output path");
  }

  server.Stop();
  Check(!server.IsRunning(), "IsRunning() false after Stop");

  // Restart on a fresh port to confirm Stop+Start cycle is clean.
  Check(server.Start(opts), "Start() after Stop succeeds again");
  server.Stop();

#ifdef _WIN32
  ::WSACleanup();
#endif

  return Failures().load(std::memory_order_relaxed);
}
