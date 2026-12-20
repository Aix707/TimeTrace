#pragma once
#include "network_data.h"
#include "reminder_types.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace tt {
using Millis = int64_t;
constexpr Millis kIdleMs = 300000;
struct Usage {
    std::string app;
    Millis startUtc{}, duration{};
};
struct Observation {
    Millis tick{}, utc{}, lastInput{};
    std::string app;
    bool available{true};
};
class Timeline {
  public:
    explicit Timeline(std::function<void(const Usage &)> sink,
                      std::function<void()> interrupted = {})
        : sink_(std::move(sink)), interrupted_(std::move(interrupted)) {}
    void observe(const Observation &next);
    void reset() {
        initialized_ = false;
    }

  private:
    Observation previous_;
    bool initialized_{};
    std::function<void(const Usage &)> sink_;
    std::function<void()> interrupted_;
};
struct LocalPart {
    std::string day;
    int hour{};
    Millis startUtc{}, duration{};
};
std::vector<LocalPart> splitLocal(const Usage &usage);
std::string localDay(Millis utc);
std::string shiftDay(const std::string &day, int days);
std::string weekStart(const std::string &day);
Millis utcNow();
struct AppInfo {
    std::string id;
    std::wstring name, path;
    bool hasUsage{true};
    std::wstring applicationName;
    bool identified{true};
};
struct AppRow {
    AppInfo app;
    Millis used{};
    std::shared_ptr<void> icon;
};
struct MergeCandidate {
    AppInfo app;
    bool related{};
    Millis used{};
    std::shared_ptr<void> icon;
};
struct NetworkRow {
    AppInfo app;
    NetworkBytes bytes;
    std::shared_ptr<void> icon;
};
struct NetworkReminderRow {
    NetworkRule rule;
    AppInfo app;
    int64_t used{};
    bool notified{};
    std::shared_ptr<void> icon;
};
struct NetworkSnapshot {
    NetworkStatus status;
    NetworkBytes bytes;
    std::vector<NetworkRow> apps;
    NetworkReminderRow totalReminder;
    std::vector<NetworkReminderRow> reminders;
    std::vector<AppInfo> reminderChoices;
    bool reminderChoicesLoaded{}, reminderReadFailed{};
};
enum class ViewPage { Usage, Reminders, Settings, Detail, Network };
struct Snapshot {
    std::string day;
    bool weekly{}, usageEnabled{true};
    uint64_t request{};
    Millis total{}, selectedTotal{};
    std::vector<Millis> buckets;
    std::vector<AppRow> apps;
    AppRow selected;
    std::vector<AppRow> members;
    bool memberIcons{};
    std::vector<AppInfo> catalog;
    std::string mergeFor;
    std::vector<MergeCandidate> mergeCandidates;
    std::vector<ReminderView> reminders;
    NetworkSnapshot network;
    std::wstring error;
    ViewPage page{ViewPage::Usage};
    bool ready{};
};
std::wstring formatDuration(Millis ms);
std::string applicationNameKey(const std::wstring &name);
std::string utf8(const std::wstring &value);
std::wstring wide(const std::string &value);
} // namespace tt
