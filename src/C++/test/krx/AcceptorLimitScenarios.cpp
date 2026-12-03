// Phase 16 (V1 plan): what an acceptor's port lets a connection that has not logged on do.
// F13: the threaded acceptor named a port above 32767 as a negative number in its log.
// S-5: SocketAcceptMaxConnections caps the connections open on a port, and
// SocketAcceptLogonTimeout closes a connection whose first message has not named a session in time.
#include <poll.h>
#include <sys/socket.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

#include <catch_amalgamated.hpp>

#include "Acceptor.h"
#include "Application.h"
#include "EventLogFactory.h"
#include "Exceptions.h"
#include "MessageStore.h"
#include "Session.h"
#include "SessionID.h"
#include "SessionSettings.h"
#include "SocketAcceptor.h"
#include "ThreadedSocketAcceptor.h"
#include "ThreadedSocketInitiator.h"
#include "Utility.h"

namespace {

using krx_test::EventLogFactory;

constexpr std::chrono::seconds kWait{5};
constexpr std::chrono::milliseconds kPollStep{10};
constexpr std::chrono::milliseconds kStillOpen{500};

int FreePort() {
  const FIX::socket_handle socket = FIX::socket_createAcceptor(0, true);
  const auto port = static_cast<std::uint16_t>(FIX::socket_hostport(socket));
  FIX::socket_close(socket);
  return port;
}

FIX::SessionSettings Settings(const std::string& text) {
  std::istringstream stream(text);
  FIX::SessionSettings settings;
  stream >> settings;
  return settings;
}

FIX::SessionID GatewaySide() {
  return {"FIX.4.4", "KRXGW", "BROKER"};
}

// The gateway's broker port, with EXTRA lines (the limits) for its one session.
FIX::SessionSettings AcceptorSettings(int port, const std::string& extra) {
  return Settings(
      "[DEFAULT]\nConnectionType=acceptor\nStartTime=00:00:00\nEndTime=00:00:00\n"
      "UseDataDictionary=N\nHeartBtInt=30\nSocketAcceptPort=" +
      std::to_string(port) +
      "\n[SESSION]\nBeginString=FIX.4.4\nSenderCompID=KRXGW\nTargetCompID=BROKER\n" + extra);
}

// The broker: a threaded initiator connecting from 127.0.0.1.
FIX::SessionSettings BrokerSettings(int port) {
  return Settings(
      "[DEFAULT]\nConnectionType=initiator\nStartTime=00:00:00\nEndTime=00:00:00\n"
      "UseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=1\nSocketConnectPort=" +
      std::to_string(port) +
      "\nSocketConnectHost=127.0.0.1\n"
      "[SESSION]\nBeginString=FIX.4.4\nSenderCompID=BROKER\nTargetCompID=KRXGW\n");
}

// The threaded or the plain acceptor, with its events in LOGS.
class Gateway {
 public:
  Gateway(bool threaded, const FIX::SessionSettings& settings, EventLogFactory& logs) {
    if (threaded) {
      acceptor_ = std::make_unique<FIX::ThreadedSocketAcceptor>(app_, store_, settings, logs);
    } else {
      acceptor_ = std::make_unique<FIX::SocketAcceptor>(app_, store_, settings, logs);
    }
    acceptor_->start();
  }

  ~Gateway() { acceptor_->stop(true); }

  Gateway(const Gateway&) = delete;
  Gateway& operator=(const Gateway&) = delete;
  Gateway(Gateway&&) = delete;
  Gateway& operator=(Gateway&&) = delete;

 private:
  FIX::NullApplication app_;
  FIX::MemoryStoreFactory store_;
  std::unique_ptr<FIX::Acceptor> acceptor_;
};

// A TCP client from 127.0.0.1 that never logs on.
class RawClient {
 public:
  explicit RawClient(int port)
      : socket_(FIX::socket_createConnector()),
        connected_(FIX::socket_connect(socket_, "127.0.0.1", port) >= 0) {}

  ~RawClient() { FIX::socket_close(socket_); }

  RawClient(const RawClient&) = delete;
  RawClient& operator=(const RawClient&) = delete;
  RawClient(RawClient&&) = delete;
  RawClient& operator=(RawClient&&) = delete;

  [[nodiscard]] bool Connected() const { return connected_; }

  // Whether the acceptor closes this connection within WAIT.
  [[nodiscard]] bool ClosedWithin(std::chrono::milliseconds wait) const {
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (std::chrono::steady_clock::now() < deadline) {
      pollfd pfd{.fd = socket_, .events = POLLIN, .revents = 0};
      if (poll(&pfd, 1, static_cast<int>(kPollStep.count())) > 0) {
        std::array<char, 256> buffer{};
        if (recv(socket_, buffer.data(), buffer.size(), 0) <= 0) {
          return true;
        }
      }
    }
    return false;
  }

  // Sends one byte of a Logon that is never finished, a little at a time.
  void SendNextByte() {
    constexpr std::string_view kStart =
        "8=FIX.4.4\x01"
        "9=70\x01"
        "35=A\x01";
    FIX::socket_send(socket_, &kStart[next_ % kStart.size()], 1);
    ++next_;
  }

 private:
  FIX::socket_handle socket_;
  bool connected_;
  std::size_t next_ = 0;
};

// Whether a new connection to PORT stays open within five seconds; the acceptor may not have
// seen an earlier close yet, so each refused one is tried again.
bool AcceptedAgain(int port) {
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (std::chrono::steady_clock::now() < deadline) {
    const RawClient next(port);
    if (next.Connected() && !next.ClosedWithin(kStillOpen)) {
      return true;
    }
  }
  return false;
}

// Whether CLIENT, sending one byte every 200 ms, is closed within five seconds.
bool ClosedWhileTrickling(RawClient& client) {
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (std::chrono::steady_clock::now() < deadline) {
    client.SendNextByte();
    if (client.ClosedWithin(std::chrono::milliseconds(200))) {
      return true;
    }
  }
  return false;
}

bool WaitLoggedOn(const FIX::SessionID& id) {
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (std::chrono::steady_clock::now() < deadline) {
    FIX::Session* session = FIX::Session::lookupSession(id);
    if (session != nullptr && session->isLoggedOn()) {
      return true;
    }
    std::this_thread::sleep_for(kPollStep);
  }
  return false;
}

bool LoggedOn(const FIX::SessionID& id) {
  FIX::Session* session = FIX::Session::lookupSession(id);
  return session != nullptr && session->isLoggedOn();
}

// The ConfigError text starting an acceptor with SETTINGS threw, or "" when none.
std::string ConfigErrorOnStart(bool threaded, const FIX::SessionSettings& settings) {
  EventLogFactory logs;
  try {
    const Gateway gateway(threaded, settings, logs);
  } catch (const FIX::ConfigError& error) {
    return error.what();
  }
  return "";
}

const char* Kind(bool threaded) {
  return threaded ? "threaded acceptor" : "plain acceptor";
}

}  // namespace

SCENARIO("An acceptor on a port above 32767 names that port in its log",
         "[krx][v1][security][f13]") {
  const bool threaded = GENERATE(true, false);
  GIVEN("a " << Kind(threaded) << " listening on a port above 32767") {
    const int port = FreePort();
    INFO("port " << port);
    REQUIRE((port > 32767));
    EventLogFactory logs;
    const Gateway gateway(threaded, AcceptorSettings(port, ""), logs);
    WHEN("a connection arrives") {
      const RawClient client(port);
      REQUIRE(client.Connected());
      THEN("the log names the port as configured") {
        CHECK(logs.WaitForEvent("on port " + std::to_string(port)));
        CHECK_FALSE(logs.HasEvent("on port -"));
      }
    }
  }
}

SCENARIO("A connection beyond a port's cap is closed at once, and the open ones stay",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  GIVEN("a " << Kind(threaded) << " whose port takes one connection") {
    const int port = FreePort();
    EventLogFactory logs;
    const Gateway gateway(threaded, AcceptorSettings(port, "SocketAcceptMaxConnections=1\n"), logs);
    const RawClient first(port);
    REQUIRE(first.Connected());
    REQUIRE(logs.WaitForEvent("Accepted connection"));
    WHEN("a second connection arrives") {
      const RawClient second(port);
      THEN("it is closed and logged, and the first stays open") {
        CHECK(second.ClosedWithin(kWait));
        CHECK(logs.WaitForEvent("SocketAcceptMaxConnections (1) reached"));
        CHECK_FALSE(first.ClosedWithin(kStillOpen));
      }
    }
  }
}

SCENARIO("When a connection on a full port closes, the next one is accepted",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  GIVEN("a " << Kind(threaded) << " whose one connection is taken") {
    const int port = FreePort();
    EventLogFactory logs;
    const Gateway gateway(threaded, AcceptorSettings(port, "SocketAcceptMaxConnections=1\n"), logs);
    auto first = std::make_unique<RawClient>(port);
    REQUIRE(first->Connected());
    REQUIRE(logs.WaitForEvent("Accepted connection"));
    WHEN("that connection closes and another arrives") {
      first.reset();
      const bool accepted = AcceptedAgain(port);
      THEN("it stays open") {
        CHECK(accepted);
      }
    }
  }
}

SCENARIO("A connection that sends nothing within the logon timeout is closed and logged",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  GIVEN("a " << Kind(threaded) << " whose port gives a connection 2 seconds to log on") {
    const int port = FreePort();
    EventLogFactory logs;
    const Gateway gateway(threaded, AcceptorSettings(port, "SocketAcceptLogonTimeout=2\n"), logs);
    WHEN("a connection sends nothing") {
      const RawClient client(port);
      REQUIRE(client.Connected());
      THEN("it stays open for the first second, then is closed and logged") {
        CHECK_FALSE(client.ClosedWithin(std::chrono::seconds(1)));
        CHECK(client.ClosedWithin(kWait));
        CHECK(logs.WaitForEvent("No Logon from 127.0.0.1 on port " + std::to_string(port)));
      }
    }
  }
}

SCENARIO("A connection trickling bytes that never make a message is closed at the logon timeout",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  GIVEN("a " << Kind(threaded) << " whose port gives a connection 1 second to log on") {
    const int port = FreePort();
    EventLogFactory logs;
    const Gateway gateway(threaded, AcceptorSettings(port, "SocketAcceptLogonTimeout=1\n"), logs);
    WHEN("a connection sends one byte of a Logon every 200 ms") {
      RawClient client(port);
      REQUIRE(client.Connected());
      const bool closed = ClosedWhileTrickling(client);
      THEN("it is closed and logged") {
        CHECK(closed);
        CHECK(logs.WaitForEvent("SocketAcceptLogonTimeout"));
      }
    }
  }
}

SCENARIO("A broker that logs on in time stays logged on past the logon timeout",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  GIVEN("a " << Kind(threaded) << " whose port gives a connection 1 second to log on") {
    const int port = FreePort();
    EventLogFactory logs;
    const Gateway gateway(threaded, AcceptorSettings(port, "SocketAcceptLogonTimeout=1\n"), logs);
    WHEN("the broker logs on") {
      FIX::NullApplication broker_app;
      FIX::MemoryStoreFactory broker_store;
      FIX::ThreadedSocketInitiator broker(broker_app, broker_store, BrokerSettings(port));
      broker.start();
      const bool logged_on = WaitLoggedOn(GatewaySide());
      std::this_thread::sleep_for(std::chrono::milliseconds(2500));
      THEN("its session is still logged on after the timeout has passed") {
        // CHECK, not REQUIRE: a failure must still reach the stop() call below.
        CHECK(logged_on);
        CHECK(LoggedOn(GatewaySide()));
        CHECK_FALSE(logs.HasEvent("No Logon"));
      }
      broker.stop(true);
    }
  }
}

SCENARIO("A cap or logon timeout that is not a whole number of at least 1 stops the acceptor",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  const std::string setting = GENERATE("SocketAcceptMaxConnections", "SocketAcceptLogonTimeout");
  const std::string value = GENERATE("0", "-1", "abc", "");
  WHEN("a " << Kind(threaded) << " starts with " << setting << "=" << value) {
    const std::string error =
        ConfigErrorOnStart(threaded, AcceptorSettings(FreePort(), setting + "=" + value + "\n"));
    THEN("it refuses with a configuration error naming the setting") {
      INFO("error: " << error);
      REQUIRE(error.contains(setting));
    }
  }
}

SCENARIO("Two sessions on one port with different limits stop the acceptor",
         "[krx][v1][security][s-5]") {
  const bool threaded = GENERATE(true, false);
  const std::string setting = GENERATE("SocketAcceptMaxConnections", "SocketAcceptLogonTimeout");
  WHEN("a " << Kind(threaded) << " starts with " << setting << " 2 and 3 on one port") {
    const FIX::SessionSettings settings = Settings(
        "[DEFAULT]\nConnectionType=acceptor\nStartTime=00:00:00\nEndTime=00:00:00\n"
        "UseDataDictionary=N\nHeartBtInt=30\nSocketAcceptPort=" +
        std::to_string(FreePort()) +
        "\n[SESSION]\nBeginString=FIX.4.4\nSenderCompID=KRXGW\nTargetCompID=ABROKER\n" + setting +
        "=2\n[SESSION]\nBeginString=FIX.4.4\nSenderCompID=KRXGW\nTargetCompID=BROKER\n" + setting +
        "=3\n");
    const std::string error = ConfigErrorOnStart(threaded, settings);
    THEN("it refuses with a configuration error naming the setting") {
      INFO("error: " << error);
      REQUIRE(error.contains(setting));
    }
  }
}
