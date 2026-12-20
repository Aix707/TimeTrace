#pragma once

#include <cstdint>
#include <limits>
#include <string>

namespace tt {
struct NetworkBytes {
    int64_t sent{}, received{};

    static constexpr int64_t add(int64_t a, int64_t b) {
        return a + (b > std::numeric_limits<int64_t>::max() - a
                        ? std::numeric_limits<int64_t>::max() - a
                        : b);
    }
    void operator+=(NetworkBytes other) {
        sent = add(sent, other.sent);
        received = add(received, other.received);
    }
    int64_t total() const {
        return add(sent, received);
    }
};

enum class NetworkPhase {
    Off, Authorizing, Starting, Recording, Suspended, Authorization, Unavailable
};

struct NetworkStatus {
    NetworkPhase phase{NetworkPhase::Off};
    bool enabled{};
    std::wstring message;
};

constexpr int64_t networkMB = 1000000, networkGB = 1000 * networkMB;

struct NetworkRule {
    std::string app; // Empty for the daily total.
    int64_t threshold{networkGB};
    bool enabled{};
};

struct NetworkThreshold {
    NetworkRule rule;
    int64_t used{};
};

std::wstring formatNetworkBytes(int64_t bytes);
std::wstring formatNetworkThreshold(int64_t bytes);
} // namespace tt
