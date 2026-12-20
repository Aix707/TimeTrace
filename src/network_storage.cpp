#include "network_storage.h"
#include "sqlite_statement.h"
#include "storage.h"
#include <algorithm>
#include <iterator>

namespace tt {
namespace {
int checkedVersion(sqlite3 *db) {
    Statement version(db, "PRAGMA user_version");
    const auto value = version.step() ? version.integer(0) : -1;
    if (value == 1 || value == 2)
        return static_cast<int>(value);
    if (value == 0) {
        Statement objects(db, "SELECT 1 FROM sqlite_schema WHERE name NOT GLOB 'sqlite_*' LIMIT 1");
        if (!objects.step())
            return 0;
    }
    throw std::runtime_error("不支持此网络记录格式");
}

const std::string &groupFor(const std::string &app, const NetworkStorage::Mapping &mapping) {
    const auto root = mapping.find(app);
    return root == mapping.end() ? app : root->second;
}
} // namespace

NetworkStorage::NetworkStorage(const std::filesystem::path &path) {
    const auto name = utf8(path.wstring());
    if (sqlite3_open_v2(name.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK) {
        sqlite3_close(db_);
        throw std::runtime_error("无法打开网络记录");
    }
    try {
        sqlite3_busy_timeout(db_, 200);
        if (checkedVersion(db_) < 2) {
            Transaction change(db_);
            const auto version = checkedVersion(db_);
            if (version == 0)
                execSql(db_, "CREATE TABLE traffic(day TEXT NOT NULL,app TEXT NOT NULL,"
                             "sent INTEGER NOT NULL CHECK(sent>=0),received INTEGER NOT NULL "
                             "CHECK(received>=0),PRIMARY KEY(day,app)) WITHOUT ROWID;"
                             "CREATE TABLE incomplete(day TEXT PRIMARY KEY) WITHOUT ROWID;");
            if (version < 2)
                execSql(db_, "CREATE TABLE traffic_rules(app TEXT PRIMARY KEY,"
                             "threshold INTEGER NOT NULL CHECK(threshold>0),"
                             "enabled INTEGER NOT NULL CHECK(enabled IN (0,1))) WITHOUT ROWID;"
                             "CREATE TABLE traffic_notified(app TEXT NOT NULL,day TEXT NOT NULL,"
                             "PRIMARY KEY(app,day)) WITHOUT ROWID;"
                             "CREATE INDEX traffic_notified_day ON traffic_notified(day);"
                             "PRAGMA user_version=2;");
            change.commit();
        }
        execSql(db_, "PRAGMA journal_mode=WAL;PRAGMA synchronous=NORMAL;");
    } catch (...) {
        sqlite3_close(db_);
        throw;
    }
}

NetworkStorage::~NetworkStorage() {
    sqlite3_close(db_);
}

std::vector<NetworkThreshold> NetworkStorage::save(const std::vector<NetworkUsage> &rows,
                                                   const std::set<std::string> &incomplete,
                                                   const std::string &today,
                                                   const Mapping &mapping, bool notify) {
    const auto &configured = rules();
    const bool trackToday = !today.empty() &&
        (daily_.has_value() || std::ranges::any_of(configured, &NetworkRule::enabled));
    if (trackToday)
        loadDay(today, mapping);
    else if (today.empty())
        daily_.reset();
    if (rows.empty() && incomplete.empty() &&
        (!notify || !trackToday || std::ranges::none_of(configured, &NetworkRule::enabled)))
        return {};
    try {
        Transaction change(db_);
        writeTraffic(rows, incomplete);
        std::vector<NetworkThreshold> events;
        if (trackToday) {
            for (const auto &row : rows) {
                if (row.day != today)
                    continue;
                daily_->sources[row.app] += row.bytes;
                daily_->total = NetworkBytes::add(daily_->total, row.bytes.total());
                if (!row.app.empty()) {
                    auto &used = daily_->apps[groupFor(row.app, mapping)];
                    used = NetworkBytes::add(used, row.bytes.total());
                }
            }
            if (notify) {
                Statement claim(db_, "INSERT OR IGNORE INTO traffic_notified VALUES(?1,?2)");
                for (const auto &rule : configured) {
                    if (!rule.enabled || daily_->notified.contains(rule.app))
                        continue;
                    const auto app = daily_->apps.find(rule.app);
                    const auto used = rule.app.empty() ? daily_->total
                        : app == daily_->apps.end() ? 0 : app->second;
                    if (used < rule.threshold)
                        continue;
                    claim.reset();
                    claim.text(1, rule.app);
                    claim.text(2, today);
                    claim.step();
                    daily_->notified.insert(rule.app);
                    if (sqlite3_changes(db_))
                        events.push_back({rule, used});
                }
            }
        }
        change.commit();
        return events;
    } catch (...) {
        // Rebuild from the last commit after a failed batch. A retry still owns all its deltas.
        daily_.reset();
        throw;
    }
}

void NetworkStorage::writeTraffic(const std::vector<NetworkUsage> &rows,
                                 const std::set<std::string> &incomplete) {
    if (!rows.empty()) {
        Statement usage(db_,
                        "INSERT INTO traffic VALUES(?1,?2,?3,?4) ON CONFLICT(day,app) DO UPDATE SET "
                        "sent=sent+min(excluded.sent,9223372036854775807-sent),"
                        "received=received+min(excluded.received,9223372036854775807-received)");
        for (const auto &row : rows) {
            usage.reset();
            usage.text(1, row.day);
            usage.text(2, row.app);
            usage.integer(3, row.bytes.sent);
            usage.integer(4, row.bytes.received);
            usage.step();
        }
    }
    if (!incomplete.empty()) {
        Statement loss(db_, "INSERT OR IGNORE INTO incomplete VALUES(?1)");
        for (const auto &day : incomplete) {
            loss.reset();
            loss.text(1, day);
            loss.step();
        }
    }
}

const std::vector<NetworkRule> &NetworkStorage::rules() {
    if (!rules_) {
        std::vector<NetworkRule> current;
        Statement rule(db_, "SELECT app,threshold,enabled FROM traffic_rules ORDER BY app");
        while (rule.step())
            current.push_back({rule.text(0), rule.integer(1), rule.integer(2) != 0});
        rules_ = std::move(current);
    }
    return *rules_;
}

bool NetworkStorage::reminderDayChanged(const std::string &day) {
    return (!daily_ || daily_->day != day) && std::ranges::any_of(rules(), &NetworkRule::enabled);
}

void NetworkStorage::setRule(const NetworkRule &rule) {
    if (rule.threshold <= 0 || rule.threshold % networkMB != 0 ||
        rule.app == "app:unidentified")
        throw std::runtime_error("请输入有效的流量阈值。");
    Statement change(db_, "INSERT INTO traffic_rules VALUES(?1,?2,?3) "
                          "ON CONFLICT(app) DO UPDATE SET threshold=excluded.threshold,"
                          "enabled=excluded.enabled");
    change.text(1, rule.app);
    change.integer(2, rule.threshold);
    change.integer(3, rule.enabled);
    change.step();
    rules_.reset();
}

void NetworkStorage::removeRule(const std::string &app) {
    if (app.empty())
        return;
    Statement remove(db_, "DELETE FROM traffic_rules WHERE app=?1");
    remove.text(1, app);
    remove.step();
    rules_.reset();
}

void NetworkStorage::loadDay(const std::string &day, const Mapping &mapping) {
    if (daily_ && daily_->day == day)
        return;
    Daily current;
    current.day = day;
    Statement usage(db_, "SELECT app,sent,received FROM traffic WHERE day=?1");
    usage.text(1, day);
    while (usage.step()) {
        const auto app = usage.text(0);
        const NetworkBytes bytes{usage.integer(1), usage.integer(2)};
        current.sources.emplace(app, bytes);
        current.total = NetworkBytes::add(current.total, bytes.total());
        if (!app.empty()) {
            auto &used = current.apps[groupFor(app, mapping)];
            used = NetworkBytes::add(used, bytes.total());
        }
    }
    Statement sent(db_, "SELECT app FROM traffic_notified WHERE day=?1");
    sent.text(1, day);
    while (sent.step())
        current.notified.insert(sent.text(0));
    daily_ = std::move(current);
}

void NetworkStorage::reconcileRules(const Mapping &mapping) {
    std::map<std::string, NetworkRule> inherited;
    std::vector<std::string> moved;
    for (const auto &rule : rules()) {
        const auto &target = groupFor(rule.app, mapping);
        if (target == rule.app)
            continue;
        moved.push_back(rule.app);
        if (target.empty() || target == "app:unidentified")
            continue;
        auto [entry, inserted] = inherited.try_emplace(target, rule);
        if (!inserted && rule.threshold < entry->second.threshold)
            entry->second = rule;
    }
    std::vector<std::pair<std::string, std::string>> notifiedMoved;
    {
        Statement scopes(db_, "SELECT DISTINCT app FROM traffic_notified WHERE app<>''");
        while (scopes.step()) {
            const auto app = scopes.text(0);
            const auto &target = groupFor(app, mapping);
            if (app != target)
                notifiedMoved.emplace_back(app, target);
        }
    }
    if (!moved.empty() || !notifiedMoved.empty()) {
        Transaction change(db_);
        if (!moved.empty()) {
            Statement inherit(db_, "INSERT OR IGNORE INTO traffic_rules VALUES(?1,?2,?3)");
            for (const auto &[target, rule] : inherited) {
                inherit.reset();
                inherit.text(1, target);
                inherit.integer(2, rule.threshold);
                inherit.integer(3, rule.enabled);
                inherit.step();
            }
            Statement remove(db_, "DELETE FROM traffic_rules WHERE app=?1");
            for (const auto &app : moved) {
                remove.reset();
                remove.text(1, app);
                remove.step();
            }
        }
        // Keep claims for deleted rules so recreating one cannot notify twice that day.
        Statement copy(db_, "INSERT OR IGNORE INTO traffic_notified SELECT ?1,day "
                            "FROM traffic_notified WHERE app=?2");
        Statement remove(db_, "DELETE FROM traffic_notified WHERE app=?1");
        for (const auto &[app, target] : notifiedMoved) {
            if (!target.empty() && target != "app:unidentified") {
                copy.reset();
                copy.text(1, target);
                copy.text(2, app);
                copy.step();
            }
            remove.reset();
            remove.text(1, app);
            remove.step();
        }
        change.commit();
        if (!moved.empty())
            rules_.reset();
    }
    if (daily_) {
        daily_->apps.clear();
        for (const auto &[app, bytes] : daily_->sources) {
            if (!app.empty()) {
                auto &used = daily_->apps[groupFor(app, mapping)];
                used = NetworkBytes::add(used, bytes.total());
            }
        }
        for (const auto &[app, target] : notifiedMoved)
            if (daily_->notified.erase(app) && !target.empty() && target != "app:unidentified")
                daily_->notified.insert(target);
    }
}

void NetworkStorage::reminderView(NetworkSnapshot &view, const std::string &day, Storage &apps,
                                 const Mapping &mapping, bool choices) {
    loadDay(day, mapping);
    view.totalReminder.used = daily_->total;
    for (const auto &rule : rules()) {
        if (rule.app.empty()) {
            view.totalReminder.rule = rule;
            view.totalReminder.notified = daily_->notified.contains(rule.app);
            continue;
        }
        AppInfo app{rule.app};
        app.name = apps.displayName(rule.app, &app.path);
        const auto used = daily_->apps.find(rule.app);
        const auto bytes = used == daily_->apps.end() ? 0 : used->second;
        if (!app.name.empty())
            view.reminders.push_back({rule, std::move(app), bytes,
                                      daily_->notified.contains(rule.app)});
    }
    if (!choices)
        return;

    std::set<std::string> listed;
    for (const auto &app : apps.applications()) {
        listed.insert(app.id);
        view.reminderChoices.push_back(app);
    }
    // Read the source IDs only when the add dialog requests its choices.
    Statement sources(db_, "SELECT DISTINCT app FROM traffic WHERE app<>''");
    while (sources.step()) {
        const auto id = groupFor(sources.text(0), mapping);
        if (id.empty() || id == "app:unidentified" || !mapping.contains(id) ||
            !listed.insert(id).second)
            continue;
        AppInfo app{id};
        app.name = apps.displayName(app.id, &app.path);
        if (!app.name.empty())
            view.reminderChoices.push_back(std::move(app));
    }
    std::ranges::sort(view.reminderChoices, {}, &AppInfo::name);
    view.reminderChoicesLoaded = true;
}

NetworkSnapshot NetworkStorage::snapshot(const std::string &day, bool weekly, Storage &apps,
                                         const Mapping &mapping) {
    const auto start = weekly ? weekStart(day) : day;
    const auto end = shiftDay(start, weekly ? 7 : 1);
    NetworkSnapshot out;
    std::map<std::string, NetworkBytes> groups;
    Statement usage(db_, "SELECT app,sent,received FROM traffic WHERE day>=?1 AND day<?2");
    usage.text(1, start);
    usage.text(2, end);
    while (usage.step()) {
        auto app = groupFor(usage.text(0), mapping);
        if (app == "app:unidentified")
            app.clear();
        const NetworkBytes bytes{usage.integer(1), usage.integer(2)};
        groups[app] += bytes;
        out.bytes += bytes;
    }
    NetworkBytes unidentified;
    for (const auto &[app, bytes] : groups) {
        std::wstring path;
        auto name = app.empty() ? std::wstring{} : apps.displayName(app, &path);
        if (name.empty())
            unidentified += bytes;
        else
            out.apps.push_back({{app, std::move(name), std::move(path)}, bytes});
    }
    if (unidentified.total())
        out.apps.push_back({{{}, L"未归属流量"}, unidentified});
    std::ranges::sort(out.apps, [](const auto &a, const auto &b) {
        return a.bytes.total() != b.bytes.total() ? a.bytes.total() > b.bytes.total()
                                                   : a.app.name < b.app.name;
    });
    return out;
}

void NetworkStorage::clear() {
    Transaction transaction(db_);
    execSql(db_, "DELETE FROM traffic;DELETE FROM incomplete;");
    transaction.commit();
    daily_.reset();
    sqlite3_exec(db_, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
}
} // namespace tt
