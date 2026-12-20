#pragma once

#include "network_data.h"
#include "network_windows.h"
#include <map>
#include <set>
#include <tuple>

namespace tt {
using NetworkSamples = std::map<std::tuple<std::string, std::wstring, std::wstring>, NetworkBytes>;

// Driven by the existing service heartbeat, on the same thread as its SQLite connections.
class NetworkMonitor {
  public:
    explicit NetworkMonitor(bool enabled);
    ~NetworkMonitor();
    NetworkMonitor(const NetworkMonitor &) = delete;
    NetworkMonitor &operator=(const NetworkMonitor &) = delete;
    void poll(bool sleeping);
    void configure(bool enabled, std::shared_ptr<void> authorization, DWORD error);
    void finish();
    void clearPending();
    const NetworkStatus &status() const { return status_; }
    const NetworkSamples &samples() const { return samples_; }
    const std::set<std::string> &incomplete() const { return incomplete_; }

  private:
    struct Pipe;
    std::unique_ptr<Pipe> pipe_;
    std::shared_ptr<void> authorization_;
    NetworkStatus status_;
    std::wstring sid_;
    DWORD session_{};
    bool retry_{true};
    NetworkSamples samples_;
    std::set<std::string> incomplete_;

    void start();
    bool read();
    void fail(DWORD error);
};
} // namespace tt
