#pragma once

#include "core.h"
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <sqlite3.h>

namespace tt {
struct NetworkUsage {
    std::string day, app;
    NetworkBytes bytes;
};
class Storage;

class NetworkStorage {
  public:
    using Mapping = std::map<std::string, std::string>;

    explicit NetworkStorage(const std::filesystem::path &path);
    ~NetworkStorage();
    NetworkStorage(const NetworkStorage &) = delete;
    NetworkStorage &operator=(const NetworkStorage &) = delete;
    std::vector<NetworkThreshold> save(const std::vector<NetworkUsage> &rows,
                                       const std::set<std::string> &incomplete,
                                       const std::string &today = {}, const Mapping &mapping = {},
                                       bool notify = false);
    NetworkSnapshot snapshot(const std::string &day, bool weekly, Storage &apps,
                             const Mapping &mapping);
    void setRule(const NetworkRule &rule);
    void removeRule(const std::string &app);
    void reconcileRules(const Mapping &mapping);
    bool reminderDayChanged(const std::string &day);
    void reminderView(NetworkSnapshot &view, const std::string &day, Storage &apps,
                      const Mapping &mapping, bool choices);
    void clear();

  private:
    sqlite3 *db_{};
    struct Daily {
        std::string day;
        std::map<std::string, NetworkBytes> sources;
        std::map<std::string, int64_t> apps;
        int64_t total{};
        std::set<std::string> notified;
    };
    std::optional<std::vector<NetworkRule>> rules_;
    std::optional<Daily> daily_;
    const std::vector<NetworkRule> &rules();
    void loadDay(const std::string &day, const Mapping &mapping);
    void writeTraffic(const std::vector<NetworkUsage> &rows, const std::set<std::string> &incomplete);
};
} // namespace tt
