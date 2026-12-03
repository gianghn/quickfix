// Logs for the acceptor scenarios: every event any of them logged, in one list to wait on.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Log.h"

namespace krx_test {

class EventLogFactory : public FIX::LogFactory {
 public:
  // The engine owns each log until it hands it back to destroy().
  FIX::Log* create() override {
    ++live_;
    return std::make_unique<EventLog>(*this).release();
  }

  FIX::Log* create(const FIX::SessionID& /*session_id*/) override {
    ++live_;
    return std::make_unique<EventLog>(*this).release();
  }

  void destroy(FIX::Log* log) override {
    --live_;
    const std::unique_ptr<FIX::Log> owned(log);
  }

  // Logs made and not yet handed back: the acceptor's own and one per session.
  [[nodiscard]] int Live() const { return live_; }

  // Whether an event holding TEXT is logged within five seconds.
  bool WaitForEvent(const std::string& text) {
    constexpr std::chrono::seconds kWait{5};
    constexpr std::chrono::milliseconds kPollStep{10};
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    while (std::chrono::steady_clock::now() < deadline) {
      if (HasEvent(text)) {
        return true;
      }
      std::this_thread::sleep_for(kPollStep);
    }
    return false;
  }

  // Whether an event holding TEXT is logged already.
  bool HasEvent(const std::string& text) {
    const std::scoped_lock lock(mutex_);
    return std::ranges::any_of(events_,
                               [&text](const std::string& event) { return event.contains(text); });
  }

 private:
  class EventLog : public FIX::Log {
   public:
    explicit EventLog(EventLogFactory& factory) : factory_(factory) {}

    void clear() override {}

    void backup() override {}

    void onIncoming(const std::string& /*message*/) override {}

    void onOutgoing(const std::string& /*message*/) override {}

    void onEvent(const std::string& text) override {
      const std::scoped_lock lock(factory_.mutex_);
      factory_.events_.push_back(text);
    }

   private:
    EventLogFactory& factory_;
  };

  std::atomic<int> live_{0};
  std::mutex mutex_;
  std::vector<std::string> events_;
};

}  // namespace krx_test
