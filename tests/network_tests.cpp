#include "network_storage.h"
#include "network_monitor.h"
#include "network_wire.h"
#include "notification_protocol.h"
#include "sqlite_statement.h"
#include "storage.h"
#include <array>
#include <iostream>

namespace {
using namespace tt;
using namespace tt::network;
unsigned checked{};

void require(bool condition, const char *description) {
    if (!condition)
        throw std::runtime_error(description);
    ++checked;
}

void protocol() {
    const uint32_t pid = 9876, size = 812;
    std::array<unsigned char, 64> payload{};
    std::memcpy(payload.data(), &pid, 4);
    std::memcpy(payload.data() + 4, &size, 4);
    Packet packet;
    for (const auto id : packetIds) {
        require(decodePacket(id, 0, payload.data(), payload.size(), packet) &&
                    packet.pid == pid && packet.size == size &&
                    packet.sent == (id == 10 || id == 26 || id == 42 || id == 58),
                "ETW payload PID, byte count and direction");
    }
    require(!decodePacket(14, 0, payload.data(), payload.size(), packet), "ignore retransmission");
    require(!decodePacket(10, 3, payload.data(), payload.size(), packet), "reject unknown versions");
    require(!decodePacket(26, 0, payload.data(), 38, packet), "reject truncated IPv6 events");
    payload[8] = 192;
    payload[12] = 10;
    require(decodePacket(10, 0, payload.data(), payload.size(), packet), "retain LAN traffic");
    payload[8] = 127;
    require(!decodePacket(11, 0, payload.data(), payload.size(), packet), "ignore IPv4 destination loopback");
    payload[8] = 192;
    payload[12] = 127;
    require(!decodePacket(42, 0, payload.data(), payload.size(), packet), "ignore IPv4 source loopback");
    payload.fill(0);
    std::memcpy(payload.data(), &pid, 4);
    std::memcpy(payload.data() + 4, &size, 4);
    payload[23] = 1;
    require(!decodePacket(27, 0, payload.data(), payload.size(), packet), "ignore IPv6 loopback");
    payload[23] = 2;
    payload[34] = payload[35] = 255;
    payload[36] = 127;
    require(!decodePacket(59, 0, payload.data(), payload.size(), packet), "ignore mapped IPv4 loopback");
    payload[36] = 192;
    require(decodePacket(59, 0, payload.data(), payload.size(), packet), "retain mapped LAN traffic");
    Frame frame{wireVersion, FrameKind::Usage, 20281231, 0, {0, 1}};
    require(validFrame(frame), "accept confirmed-account unknown usage");
    frame.bytes.sent = -1;
    require(!validFrame(frame), "reject negative counters");
    frame.bytes.sent = 0;
    std::ranges::fill(frame.path, wchar_t{'x'});
    require(!validFrame(frame), "reject unterminated paths");
    require(validDay(20280229) && !validDay(20270229) && !validDay(21000229), "calendar validation");
    require(dayString(20281231) == "2028-12-31", "wire day format");
}

void permission() {
    if (currentUserSid() != L"S-1-5-18") {
        const auto name = pipeName(L"Test." + std::to_wstring(GetCurrentProcessId()), 0);
        DWORD result{};
        const auto server = createCollectorPipe(name, result);
        require(server && result == ERROR_SUCCESS, "ordinary instance creates restricted pipe");
        Handle client(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr));
        const auto error = GetLastError();
        require(client.get() == INVALID_HANDLE_VALUE && error == ERROR_ACCESS_DENIED,
                "ordinary account cannot impersonate the collector client");
    }
    NetworkMonitor monitor(false);
    monitor.poll(false);
    require(!monitor.status().enabled && monitor.status().phase == NetworkPhase::Off,
            "disabled monitor stays inactive");
    monitor.configure(true, {}, ERROR_CANCELLED);
    monitor.poll(false);
    require(!monitor.status().enabled && monitor.status().phase == NetworkPhase::Authorization &&
                monitor.samples().empty(),
            "canceled authorization leaves collection disabled");
    monitor.configure(false, {}, 0);
    NetworkMonitor sleeping(true);
    sleeping.poll(true);
    require(sleeping.status().enabled && sleeping.status().phase == NetworkPhase::Suspended,
            "stored opt-in is held during system sleep");
}

std::vector<std::string> incompleteDays(const std::filesystem::path &path) {
    sqlite3 *raw{};
    const auto result = sqlite3_open_v2(utf8(path.wstring()).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    if (result != SQLITE_OK)
        throw std::runtime_error("Read isolated network database");
    Statement query(db.get(), "SELECT day FROM incomplete ORDER BY day");
    std::vector<std::string> days;
    while (query.step())
        days.push_back(query.text(0));
    return days;
}

void storage(const std::filesystem::path &directory) {
    Storage apps(directory / L"data.db");
    const std::string first = "2026-12-13"; // Sunday.
    const std::string next = "2026-12-14";
    const auto path = directory / L"network.db";
    apps.app({"a", L"星塔旅人", L"A.exe"});
    apps.app({"b", L"后台组件", L"B.exe"});
    apps.app({"c", L"星塔旅人", L"C.exe"});
    const auto initial = apps.appMappings();
    const auto root = initial.at("a");
    const auto other = root == "a" ? "c" : "a";
    require(initial.at("c") == root && apps.applications().empty(),
            "same-name sources group without appearing as screen usage");
    {
        NetworkStorage network(path);
        network.save({{first, "a", {16, 75}}, {first, "a", {4, 25}}, {first, "c", {3, 40}},
                      {first, "b", {2, 55}}, {first, "", {0, 11}}, {next, "a", {14, 22}}},
                     {next});
        auto day = network.snapshot(first, false, apps, apps.appMappings());
        require(day.bytes.total() == 231 && day.bytes.sent == 25 && day.bytes.received == 206 &&
                    day.apps.size() == 3 && day.apps[0].app.id == root &&
                    day.apps[0].bytes.total() == 163,
                "sum upload and download by current group and sort rows");
        auto afterMidnight = network.snapshot(next, true, apps, apps.appMappings());
        require(afterMidnight.bytes.total() == 36 && incompleteDays(path) == std::vector{next}, "Monday week boundary");
        require(network.snapshot(first, true, apps, apps.appMappings()).bytes.total() == 231,
                "exclude next week from Sunday query");

        apps.mergeApps("b", root);
        apps.renameApp(root, L"自定义分类");
        auto merged = network.snapshot(first, false, apps, apps.appMappings());
        require(merged.apps.size() == 2 && merged.apps[0].app.name == L"自定义分类" &&
                    merged.apps[0].bytes.total() == 220 && merged.apps[1].app.id.empty(),
                "history follows manual grouping and rename");
        apps.setPrimary(root, other);
        auto primary = network.snapshot(first, false, apps, apps.appMappings());
        require(primary.apps[0].app.id == other && primary.apps[0].app.name == L"星塔旅人" &&
                    primary.apps[0].bytes.total() == 220 &&
                    primary.apps[0].app.path == (root == "a" ? L"C.exe" : L"A.exe"),
                "history follows primary source and icon path");
        apps.moveMember(other, "b", {});
        require(network.snapshot(first, false, apps, apps.appMappings()).apps.size() == 3,
                "separating a source restores its traffic");

        bool rejected = false;
        try {
            network.save({{next, "a", {20, 30}}, {next, "b", {-1, 9}}}, {});
        } catch (const std::exception &) {
            rejected = true;
        }
        require(rejected && network.snapshot(next, false, apps, apps.appMappings()).bytes.total() == 36,
                "failed batch rolls back preceding rows");
    }
    {
        NetworkStorage reopened(path);
        require(reopened.snapshot(next, false, apps, apps.appMappings()).bytes.total() == 36,
                "network history survives reopening");
        apps.save({{"a", utcNow(), 25}});
        reopened.clear();
        auto empty = reopened.snapshot(next, false, apps, apps.appMappings());
        require(empty.apps.empty() && !empty.bytes.total() && incompleteDays(path).empty(),
                "clear traffic and its incomplete markers");
        require(apps.snapshot(localDay(utcNow()), false).total == 25 &&
                    apps.appMappings().at(root) == other,
                "network clear preserves time and grouping");
    }
}

void reminders(const std::filesystem::path &directory) {
    const auto path = directory / L"network-v1.db";
    const std::string day = "2026-12-18", next = "2026-12-19";
    sqlite3 *raw{};
    if (sqlite3_open(utf8(path.wstring()).c_str(), &raw) != SQLITE_OK) {
        sqlite3_close(raw);
        throw std::runtime_error("create version 1 fixture");
    }
    {
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> fixture(raw, sqlite3_close);
        execSql(raw, "CREATE TABLE traffic(day TEXT NOT NULL,app TEXT NOT NULL,sent INTEGER NOT NULL "
                     "CHECK(sent>=0),received INTEGER NOT NULL CHECK(received>=0),"
                     "PRIMARY KEY(day,app)) WITHOUT ROWID;"
                     "CREATE TABLE incomplete(day TEXT PRIMARY KEY) WITHOUT ROWID;"
                     "INSERT INTO traffic VALUES('2026-12-18','app-a',400000,500000),"
                     "('2026-12-18','',0,100000);"
                     "INSERT INTO incomplete VALUES('2026-12-18');PRAGMA user_version=1;");
    }
    Storage apps(directory / L"reminder-apps.db");
    apps.app({"app-a", L"Edge", L"Edge.exe"});
    apps.app({"app-b", L"编码器", L"Encoder.exe"});
    apps.app({"app-c", L"下载程序", L"Downloader.exe"});
    apps.save({{"app-c", utcNow(), 40}});
    auto mapping = apps.appMappings();
    {
        NetworkStorage net(path);
        auto migrated = net.snapshot(day, false, apps, mapping);
        require(migrated.bytes.total() == networkMB && incompleteDays(path) == std::vector{day},
                "additive version 1 migration preserves traffic and completeness");
        NetworkSnapshot initial;
        net.reminderView(initial, day, apps, mapping, true);
        require(!initial.totalReminder.rule.enabled && initial.totalReminder.used == networkMB &&
                    initial.reminderChoicesLoaded && initial.reminderChoices.size() == 2 &&
                    apps.applications().size() == 1,
                "choices include recognized background traffic and foreground time");
        net.setRule({"", networkMB, true});
        net.setRule({"app-a", networkMB, true});
        require(net.save({}, {}, day, mapping, false).empty(), "a paused recorder does not notify");
        auto total = net.save({}, {}, day, mapping, true);
        require(total.size() == 1 && total.front().rule.app.empty() &&
                    total.front().used == networkMB,
                "daily total includes unattributed data and checks saved bytes on enable");
        auto edge = net.save({{day, "app-a", {0, 100000}}}, {}, day, mapping, true);
        require(edge.size() == 1 && edge.front().rule.app == "app-a" &&
                    edge.front().used == networkMB, "application threshold is independent of total");
        net.setRule({"app-a", 2 * networkMB, false});
        net.removeRule("app-a");
        net.setRule({"app-a", networkMB, true});
        require(net.save({}, {}, day, mapping, true).empty(), "remove and recreate keeps the day claim");
        net.setRule({"app-b", 3 * networkMB, true});
        apps.mergeApps("app-a", "app-b");
        mapping = apps.appMappings();
        net.reconcileRules(mapping);
        NetworkSnapshot merged;
        net.reminderView(merged, day, apps, mapping, false);
        require(merged.reminders.size() == 1 && merged.reminders[0].rule.app == "app-b" &&
                    merged.reminders[0].rule.threshold == 3 * networkMB &&
                    merged.reminders[0].used == networkMB && merged.reminders[0].notified,
                "merge keeps the target threshold and inherits an already-sent notice");
        net.save({{day, "app-b", {networkMB, 0}}}, {}, day, mapping, true);
        apps.setPrimary("app-b", "app-a");
        apps.renameApp("app-a", L"浏览工具");
        mapping = apps.appMappings();
        net.reconcileRules(mapping);
        NetworkSnapshot primary;
        net.reminderView(primary, day, apps, mapping, false);
        require(primary.reminders[0].app.id == "app-a" && primary.reminders[0].app.name == L"浏览工具" &&
                    primary.reminders[0].notified, "rule and day claim follow a renamed primary source");
        apps.moveMember("app-a", "app-b", {});
        mapping = apps.appMappings();
        net.reconcileRules(mapping);
        NetworkSnapshot split;
        net.reminderView(split, day, apps, mapping, false);
        require(split.reminders.size() == 1 && split.reminders[0].app.id == "app-a" &&
                    split.reminders[0].used == networkMB, "removed member contributes no bytes or new rule");

        net.setRule({"app-a", networkMB, true});
        bool failed{};
        try {
            net.save({{next, "app-a", {networkMB, 0}}, {next, "app-b", {-1, 0}}}, {}, next,
                     mapping, true);
        } catch (const std::exception &) { failed = true; }
        require(failed && net.snapshot(next, false, apps, mapping).bytes.total() == 0,
                "failed traffic commit saves no bytes or claims");
        auto afterMidnight = net.save({{day, "app-b", {networkMB, 0}},
                                       {next, "app-a", {networkMB, 0}}}, {}, next, mapping, true);
        require(afterMidnight.size() == 2 && afterMidnight[0].used == networkMB &&
                    afterMidnight[1].used == networkMB, "late old-day batch leaves next-day counts intact");
    }
    {
        NetworkStorage reopened(path);
        require(reopened.save({}, {}, next, mapping, true).empty(), "restart preserves both claims");
        reopened.clear();
        NetworkSnapshot cleared;
        reopened.reminderView(cleared, next, apps, mapping, false);
        require(cleared.totalReminder.used == 0 && cleared.totalReminder.notified &&
                    cleared.reminders.size() == 1 && cleared.reminders.front().notified &&
                    apps.snapshot(localDay(utcNow()), false).total > 0,
                "clearing traffic resets counters while preserving time, rules and same-day claims");
        const auto newer = "2026-12-20";
        reopened.setRule({"app-a", 5 * networkMB, true});
        reopened.setRule({"app-b", 2 * networkMB, true});
        apps.mergeApps(std::vector<std::string>{"app-a", "app-b"}, "app-c");
        mapping = apps.appMappings();
        reopened.reconcileRules(mapping);
        NetworkSnapshot inheritance;
        reopened.reminderView(inheritance, newer, apps, mapping, false);
        require(inheritance.reminders.size() == 1 && inheritance.reminders.front().app.id == "app-c" &&
                    inheritance.reminders.front().rule.threshold == 2 * networkMB,
                "destination without a rule inherits the lowest incoming threshold");
    }
    ReminderEvent event;
    event.rule.kind = ReminderKind::Network;
    event.rule.threshold = 2 * networkGB;
    event.used = 2300 * networkMB;
    event.rule.app = "app:edge";
    event.name = L"Edge & Tools";
    const auto xml = reminderToastXml(event);
    require(xml.find(L"Edge &amp; Tools") != std::wstring::npos &&
                xml.find(L"2 GB") != std::wstring::npos &&
                xml.find(L"timetrace://reminders?section=apps") != std::wstring::npos &&
                xml.find(L"<actions>") == std::wstring::npos, "network toast uses bytes and the reminders route");
    require(formatNetworkThreshold(1536 * networkMB) == L"1536 MB" &&
                formatNetworkThreshold(2 * networkGB) == L"2 GB", "edit displays exact decimal thresholds");
    const auto link = parseReminderUri(L"timetrace://reminders?section=traffic");
    const auto appsLink = parseReminderUri(L"timetrace://reminders?section=apps");
    require(link && link->section == ReminderSection::Traffic && !link->action &&
                appsLink && appsLink->section == ReminderSection::Apps && !appsLink->action &&
                !parseReminderUri(L"timetrace://reminders?section=traffic&action=mute"),
            "traffic links open their section without accepting notification actions");
    event.rule.app.clear();
    event.name.clear();
    require(reminderToastXml(event).find(L"timetrace://reminders?section=traffic") != std::wstring::npos,
            "daily total notifications open the traffic section");
}
} // namespace

int main() {
    const auto directory = std::filesystem::temp_directory_path() /
                           (L"timetrace-network-tests-" + std::to_wstring(GetCurrentProcessId()) +
                            L"-" + std::to_wstring(GetTickCount64()));
    try {
        protocol();
        permission();
        std::filesystem::create_directory(directory);
        storage(directory);
        reminders(directory);
        for (const auto *file : {L"data.db", L"network.db", L"data.db-wal", L"data.db-shm",
                                 L"network.db-wal", L"network.db-shm", L"network-v1.db",
                                 L"network-v1.db-wal", L"network-v1.db-shm", L"reminder-apps.db",
                                 L"reminder-apps.db-wal", L"reminder-apps.db-shm"})
            std::filesystem::remove(directory / file);
        std::filesystem::remove(directory);
        std::cout << "PASS: " << checked << " network checks\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
