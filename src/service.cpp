#include "platform.h"
#include "network_monitor.h"
#include "network_storage.h"
#include "reminders.h"
#include <algorithm>
#include <set>
#include <objbase.h>

namespace tt {
Service::Service(std::filesystem::path dir, HWND target)
    : directory_(std::move(dir)), target_(target), thread_([this] { run(); }) {}
Service::~Service() {
    finish();
}
bool Service::finish() {
    send({Command::Stop});
    if (thread_.joinable())
        thread_.join();
    return shutdownSaved_;
}
void Service::send(Command command) {
    std::lock_guard lock(mutex_);
    if (!alive_)
        return;
    if (command.kind == Command::Query || command.kind == Command::ReleaseView)
        std::erase_if(queue_,
                      [](const Command &pending) { return pending.kind == Command::Query; });
    queue_.push_back(std::move(command));
    ready_.notify_one();
}
void Service::run() {
    auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        if (FAILED(apartment))
            throw std::runtime_error("Cannot initialize background apartment");
        Storage db(directory_ / L"data.db");
        db.migrateStatisticsSettings();
        AppResolver resolver;
        bool usageEnabled = db.getSetting("usage.enabled", "1") == "1";
        bool networkEnabled = db.getSetting("network.enabled", "0") == "1";
        NetworkMonitor network(networkEnabled);
        std::unique_ptr<NetworkStorage> networkDb;
        auto networkPath = directory_ / L"network.db";
        std::wstring networkError;
        uint64_t networkSaved = GetTickCount64();
        bool networkMappingDirty = true, networkCheckDue = false;
        std::map<std::pair<std::wstring, std::wstring>, std::string> networkSources;
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid)))
            throw std::runtime_error("Cannot create reminder session identity");
        wchar_t token[40]{};
        StringFromGUID2(guid, token, 40);
        std::wstring seed = token;
        seed.erase(std::remove(seed.begin(), seed.end(), L'{'), seed.end());
        seed.erase(std::remove(seed.begin(), seed.end(), L'}'), seed.end());
        ReminderEngine engine(utf8(seed));
        auto today = localDay(utcNow());
        engine.load(db.reminderRules(), db.reminderStates(today), db.dailyUsage(today), today,
                    true);
        auto mapping = db.appMappings();
        std::map<std::string, ResolvedApp> registered;
        std::map<std::string, ResolvedApp> registrations;
        for (const auto &app : db.identitySources()) {
            if (!app.id.starts_with("app:"))
                registrations.emplace(app.id, resolver.identify(app));
        }
        std::vector<Usage> pending;
        struct Activity {
            Usage usage;
            std::string day;
            bool interrupted{};
        };
        std::deque<Activity> activities;
        Sample latest{};
        std::wstring error;
        std::unordered_map<std::wstring, std::shared_ptr<void>> icons;
        Millis savedTick = static_cast<Millis>(GetTickCount64());
        auto persist = [&] {
            db.commit(pending, engine.dirty() ? engine.states() : std::vector<ReminderState>{});
            pending.clear();
            engine.saved();
            savedTick = static_cast<Millis>(GetTickCount64());
        };
        auto changeDay = [&](const std::string &day) {
            if (day == engine.day())
                return;
            persist();
            engine.changeDay(db.reminderStates(day), db.dailyUsage(day), day);
        };
        Timeline timeline(
            [&](const Usage &usage) {
                for (const auto &part : splitLocal(usage)) {
                    if (!activities.empty() && !activities.back().interrupted &&
                        activities.back().day == part.day &&
                        activities.back().usage.app == usage.app &&
                        activities.back().usage.startUtc + activities.back().usage.duration ==
                            part.startUtc)
                        activities.back().usage.duration += part.duration;
                    else
                        activities.push_back({{usage.app, part.startUtc, part.duration}, part.day});
                }
            },
            [&] {
                if (activities.empty() || !activities.back().interrupted)
                    activities.push_back({{}, {}, true});
            });
        auto reload = [&](bool resetDevice = false) {
            auto day = engine.day();
            engine.load(db.reminderRules(), db.reminderStates(day), db.dailyUsage(day), day,
                        resetDevice);
            auto current = db.appMappings();
            if (current != mapping) {
                mapping = std::move(current);
                networkMappingDirty = true;
                networkCheckDue = true;
            }
        };
        bool mappingsChanged = false;
        auto consume = [&] {
            if (mappingsChanged) {
                reload();
                mappingsChanged = false;
            }
            if (!registrations.empty()) {
                // Commit the old mapping before regrouping reminder rules and states.
                persist();
                for (auto it = registrations.begin(); it != registrations.end();) {
                    const auto &app = it->second;
                    db.registerApp(app.source, app.representative);
                    mappingsChanged = true;
                    registered.insert_or_assign(it->first, app);
                    it = registrations.erase(it);
                }
                reload();
                mappingsChanged = false;
            }
            // Timeline callbacks never write to SQLite. A failed day transition leaves
            // this unconsumed event queued while Timeline still advances exactly once.
            while (!activities.empty()) {
                const auto &activity = activities.front();
                if (activity.interrupted) {
                    engine.resetDevice();
                } else {
                    changeDay(activity.day);
                    const auto &usage = activity.usage;
                    auto root = mapping.find(usage.app);
                    engine.add(root == mapping.end() ? usage.app : root->second, usage.duration);
                    if (!usage.app.empty()) {
                        if (!pending.empty() && pending.back().app == usage.app &&
                            pending.back().startUtc + pending.back().duration == usage.startUtc)
                            pending.back().duration += usage.duration;
                        else
                            pending.push_back(usage);
                    }
                }
                activities.pop_front();
            }
        };
        auto available = [&] {
            return usageEnabled && latest.tick > 0 && !latest.locked && !latest.sleeping &&
                   latest.tick - latest.lastInput < kIdleMs;
        };
        auto postNotice = [&](ReminderEvent event) {
            if (!event.rule.app.empty()) {
                try {
                    event.name = db.displayName(event.rule.app);
                } catch (const std::exception &) {
                    // The event is committed. A metadata error can only affect its label.
                }
            }
            auto message = std::make_unique<ReminderEvent>(std::move(event));
            if (PostMessageW(target_, WM_NOTICE, 0, reinterpret_cast<LPARAM>(message.get())))
                message.release();
        };
        auto evaluate = [&] {
            if (!engine.due(available()))
                return;
            auto before = engine;
            auto events = engine.evaluate(true);
            try {
                persist();
            } catch (...) {
                engine = std::move(before);
                throw;
            }
            for (auto &event : events)
                postNotice(std::move(event));
        };
        auto openNetworkDb = [&](bool create = false) -> NetworkStorage * {
            if (!networkDb) {
                std::error_code missing;
                if (create || !network.samples().empty() || !network.incomplete().empty() ||
                    std::filesystem::exists(networkPath, missing))
                    networkDb = std::make_unique<NetworkStorage>(networkPath);
                else if (missing)
                    throw std::system_error(missing);
            }
            if (networkDb && networkMappingDirty) {
                networkDb->reconcileRules(mapping);
                networkMappingDirty = false;
            }
            return networkDb.get();
        };
        auto syncNetworkRules = [&] {
            if (!networkMappingDirty)
                return;
            try {
                openNetworkDb();
            } catch (...) {
                // Time groups and reminders remain available while the network DB is busy.
                networkError = L"暂时无法更新流量提醒的归属";
            }
        };
        auto pollNetwork = [&](bool sleeping) {
            try {
                const auto phase = network.status().phase;
                network.poll(sleeping);
                if (phase != NetworkPhase::Recording &&
                    network.status().phase == NetworkPhase::Recording)
                    networkCheckDue = true;
                if (networkEnabled != network.status().enabled) {
                    db.setSetting("network.enabled", network.status().enabled ? "1" : "0");
                    networkEnabled = network.status().enabled;
                }
            } catch (...) {
                networkError = L"暂时无法更新网络统计";
            }
        };
        auto saveNetwork = [&](bool allowNotify = true) {
            networkSaved = GetTickCount64();
            const bool pendingTraffic = !network.samples().empty() || !network.incomplete().empty();
            const bool recording = allowNotify && !latest.sleeping &&
                                   network.status().phase == NetworkPhase::Recording;
            if (!pendingTraffic && !recording)
                return;
            std::vector<NetworkThreshold> events;
            bool newSources = false;
            try {
                const auto today = localDay(utcNow());
                if (!pendingTraffic) {
                    if (!networkDb && !networkCheckDue)
                        return;
                    auto store = openNetworkDb();
                    if (!store) {
                        networkCheckDue = false;
                        return;
                    }
                    if (!networkCheckDue && !store->reminderDayChanged(today))
                        return;
                }
                std::vector<NetworkUsage> rows;
                rows.reserve(network.samples().size());
                for (const auto &[key, bytes] : network.samples()) {
                    const auto &[day, path, appId] = key;
                    auto name = std::make_pair(identityPath(path), appId);
                    auto found = networkSources.find(name);
                    if (found == networkSources.end()) {
                        auto app = resolver.identifyNetwork(path, appId);
                        if (app.source.identified && !app.source.id.empty() &&
                            !mapping.contains(app.source.id) &&
                            !registered.contains(app.source.id)) {
                            // Persist time with the old grouping before adding an identity.
                            if (!newSources) {
                                consume();
                                persist();
                            }
                            db.registerApp(app.source, app.representative);
                            mappingsChanged = newSources = true;
                        }
                        if (networkSources.size() >= 256)
                            networkSources.erase(networkSources.begin());
                        found = networkSources.emplace(std::move(name), app.source.identified
                                                            ? app.source.id : std::string{}).first;
                    }
                    rows.push_back({day, found->second, bytes});
                }
                if (newSources || mappingsChanged) {
                    reload();
                    mappingsChanged = false;
                }
                events = openNetworkDb()->save(rows, network.incomplete(), today, mapping, recording);
                network.clearPending();
                networkCheckDue = false;
                networkError.clear();
            } catch (...) {
                // Keep the aggregate for the next attempt. Identity registration is idempotent.
                networkError = L"暂时无法保存流量记录";
            }
            for (const auto &event : events) {
                ReminderEvent notice;
                notice.rule.kind = ReminderKind::Network;
                notice.rule.app = event.rule.app;
                notice.rule.threshold = event.rule.threshold;
                notice.used = event.used;
                postNotice(std::move(notice));
            }
        };
        auto snapshot = [&](const Command &command) {
            auto data = std::make_unique<Snapshot>();
            std::wstring readError;
            data->day = command.day;
            data->weekly = command.weekly;
            if (command.page == ViewPage::Network) {
                try {
                    if (auto store = openNetworkDb())
                        data->network = store->snapshot(command.day, command.weekly, db, mapping);
                } catch (...) {
                    readError = L"无法读取流量记录";
                }
            } else if (command.page == ViewPage::Usage || command.page == ViewPage::Detail) {
                *data = db.snapshot(command.day, command.weekly, command.app);
            }
            if (command.page == ViewPage::Detail || command.page == ViewPage::Reminders)
                data->reminders = engine.views();
            data->page = command.page;
            data->ready = true;
            data->network.status = network.status();
            if (command.page == ViewPage::Reminders) {
                try {
                    if (auto store = openNetworkDb())
                        store->reminderView(data->network, localDay(utcNow()), db, mapping,
                                            command.reminderChoices);
                } catch (...) {
                    data->network.totalReminder = {};
                    data->network.reminders.clear();
                    data->network.reminderChoices.clear();
                    data->network.reminderChoicesLoaded = false;
                    data->network.reminderReadFailed = true;
                    readError = L"无法读取流量提醒";
                }
                if (command.reminderChoices && !data->network.reminderChoicesLoaded) {
                    data->network.reminderChoices = db.applications();
                    data->network.reminderChoicesLoaded = true;
                }
            }
            if (!readError.empty() || !networkError.empty()) {
                if (data->network.status.phase != NetworkPhase::Authorization)
                    data->network.status.phase = NetworkPhase::Unavailable;
                data->network.status.message = readError.empty() ? networkError : std::move(readError);
            }
            data->request = command.request;
            data->memberIcons = command.memberIcons;
            std::unordered_map<std::string, const AppInfo *> sources;
            for (const auto &app : data->catalog)
                sources.emplace(app.id, &app);
            for (const auto &row : data->network.apps)
                sources.emplace(row.app.id, &row.app);
            for (const auto &row : data->network.reminders)
                sources.emplace(row.app.id, &row.app);
            for (const auto &member : data->members)
                sources.insert_or_assign(member.app.id, &member.app);
            if (!data->selected.app.id.empty())
                sources.insert_or_assign(data->selected.app.id, &data->selected.app);
            if (!command.mergeFor.empty()) {
                data->mergeFor = command.mergeFor;
                data->mergeCandidates = resolver.mergeCandidates(data->catalog, command.mergeFor);
                std::unordered_map<std::string, Millis> usage;
                for (const auto &row : data->apps)
                    usage.emplace(row.app.id, row.used);
                for (auto &candidate : data->mergeCandidates)
                    if (auto found = usage.find(candidate.app.id); found != usage.end())
                        candidate.used = found->second;
            }
            std::vector<AppInfo> reminderSources;
            reminderSources.reserve(data->reminders.size());
            for (auto &view : data->reminders) {
                if (view.rule.kind == ReminderKind::Device) {
                    view.name = L"休息提醒";
                    continue;
                }
                auto found = sources.find(view.rule.app);
                if (found == sources.end()) {
                    AppInfo source{view.rule.app};
                    source.name = db.displayName(view.rule.app, &source.path);
                    reminderSources.push_back(std::move(source));
                    const auto &app = reminderSources.back();
                    found = sources.emplace(app.id, &app).first;
                }
                view.name = found->second->name;
            }
            auto needed = command.iconApps;
            if (needed.empty() && command.page == ViewPage::Network)
                for (const auto &row : data->network.apps) {
                    if (needed.size() >= std::min<size_t>(64, command.iconCount))
                        break;
                    needed.push_back(row.app.id);
                }
            if (needed.empty())
                for (const auto &row : data->apps) {
                    if (needed.size() >= std::min<size_t>(64, command.iconCount))
                        break;
                    needed.push_back(row.app.id);
                }
            if (!data->selected.app.id.empty())
                needed.insert(needed.begin(), data->selected.app.id);
            if (command.memberIcons)
                for (const auto &member : data->members)
                    needed.push_back(member.app.id);
            for (const auto &candidate : data->mergeCandidates)
                needed.push_back(candidate.app.id);
            std::set<std::string> unique;
            std::erase_if(needed, [&](const auto &id) { return !unique.insert(id).second; });
            if (needed.size() > 64)
                needed.resize(64);
            std::set<std::wstring> paths;
            for (const auto &id : needed) {
                auto source = sources.find(id);
                if (source != sources.end() && !source->second->path.empty())
                    paths.insert(source->second->path);
            }
            std::erase_if(icons, [&](const auto &item) { return !paths.contains(item.first); });
            for (const auto &path : paths) {
                auto [found, inserted] = icons.try_emplace(path);
                // Cache failures too, sharing up to 64 paths for the current view.
                if (inserted)
                    found->second = loadAppIcon(path);
            }
            auto icon = [&](const AppInfo &app) -> std::shared_ptr<void> {
                auto found = icons.find(app.path);
                return found == icons.end() ? nullptr : found->second;
            };
            for (auto &row : data->apps)
                row.icon = icon(row.app);
            for (auto &row : data->network.apps)
                row.icon = icon(row.app);
            for (auto &row : data->network.reminders)
                row.icon = icon(row.app);
            data->selected.icon = icon(data->selected.app);
            if (command.memberIcons)
                for (auto &member : data->members)
                    member.icon = icon(member.app);
            for (auto &candidate : data->mergeCandidates)
                candidate.icon = icon(candidate.app);
            for (auto &view : data->reminders)
                if (auto found = sources.find(view.rule.app); found != sources.end())
                    view.icon = icon(*found->second);
            data->usageEnabled = usageEnabled;
            if (data->error.empty())
                data->error = error;
            if (PostMessageW(target_, WM_SNAPSHOT, 0, reinterpret_cast<LPARAM>(data.get())))
                data.release();
        };
        bool stop = false;
        unsigned stopAttempts{};
        while (!stop) {
            Command command;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [&] { return !queue_.empty(); });
                command = std::move(queue_.front());
                queue_.pop_front();
            }
            try {
                error.clear();
                switch (command.kind) {
                case Command::ConfigureUsage:
                    if (command.enabled == usageEnabled)
                        break;
                    db.setSetting("usage.enabled", command.enabled ? "1" : "0");
                    usageEnabled = command.enabled;
                    [[fallthrough]];
                case Command::Observe: {
                    if (latest.tick && command.sample.tick < latest.tick)
                        break;
                    const bool networkTransition = latest.sleeping != command.sample.sleeping;
                    latest = command.sample;
                    if (latest.heartbeat || networkTransition)
                        pollNetwork(latest.sleeping);
                    bool collecting = usageEnabled && !latest.locked && !latest.sleeping;
                    auto app =
                        collecting ? resolver.resolve(latest.window, latest.pid) : ResolvedApp{};
                    if (!app.source.id.empty()) {
                        auto previous = registered.find(app.source.id);
                        if (previous == registered.end() ||
                            previous->second.representative.id != app.representative.id ||
                            previous->second.representative.name != app.representative.name ||
                            previous->second.representative.path != app.representative.path ||
                            previous->second.source.name != app.source.name ||
                            previous->second.source.applicationName != app.source.applicationName ||
                            previous->second.source.identified != app.source.identified ||
                            previous->second.source.path != app.source.path)
                            registrations.insert_or_assign(app.source.id, app);
                    }
                    timeline.observe(
                        {latest.tick, latest.utc, latest.lastInput, app.source.id, collecting});
                    consume();
                    changeDay(localDay(latest.utc));
                    evaluate();
                    if (command.kind == Command::ConfigureUsage || latest.tick - savedTick >= 5000)
                        persist();
                    if ((latest.heartbeat || networkTransition) &&
                        (networkTransition || GetTickCount64() - networkSaved >= 5000))
                        saveNetwork();
                    break;
                }
                case Command::Query:
                    consume();
                    if (command.page != ViewPage::Network && command.page != ViewPage::Settings) {
                        persist();
                        evaluate();
                    }
                    snapshot(command);
                    break;
                case Command::ReleaseView:
                    icons.clear();
                    break;
                case Command::SetReminder: {
                    consume();
                    persist();
                    auto changed = db.setReminder(command.app, command.value, command.enabled);
                    if (changed)
                        reload(command.app.empty());
                    evaluate();
                    break;
                }
                case Command::RemoveReminder:
                    consume();
                    persist();
                    db.removeReminder(command.value);
                    reload();
                    break;
                case Command::ActOnReminder: {
                    consume();
                    changeDay(localDay(utcNow()));
                    auto before = engine;
                    if (engine.apply(command.action)) {
                        try {
                            persist();
                        } catch (...) {
                            engine = std::move(before);
                            throw;
                        }
                    }
                    break;
                }
                case Command::Rename:
                case Command::Merge:
                case Command::Unmerge:
                case Command::SetPrimary: {
                    consume();
                    persist();
                    switch (command.kind) {
                    case Command::Rename:
                        db.renameApp(command.app, command.name, command.confirmed);
                        break;
                    case Command::Merge:
                        if (command.mergeApps.empty())
                            db.mergeApps(command.app, command.target);
                        else
                            db.mergeApps(command.mergeApps, command.target);
                        break;
                    case Command::Unmerge:
                        db.moveMember(command.app, command.target, command.destination, command.name);
                        break;
                    default:
                        db.setPrimary(command.app, command.target, command.confirmed);
                        break;
                    }
                    reload();
                    syncNetworkRules();
                    evaluate();
                    break;
                }
                case Command::Clear:
                    db.clear();
                    pending.clear();
                    activities.clear();
                    timeline.reset();
                    reload(true);
                    break;
                case Command::ConfigureNetwork:
                    network.configure(command.enabled, std::move(command.networkAuthorization),
                                      command.networkError);
                    pollNetwork(latest.sleeping);
                    saveNetwork();
                    break;
                case Command::SetNetworkRule:
                case Command::RemoveNetworkRule: {
                    auto app = command.app;
                    if (!app.empty()) {
                        auto target = mapping.find(app);
                        if (target == mapping.end() || target->second.empty() ||
                            target->second == "app:unidentified" || db.displayName(target->second).empty())
                            throw std::runtime_error("请选择已识别的应用。");
                        app = target->second;
                    }
                    auto *store = openNetworkDb(true);
                    if (command.kind == Command::SetNetworkRule)
                        store->setRule({app, command.value, command.enabled});
                    else
                        store->removeRule(app);
                    networkError.clear();
                    networkCheckDue = true;
                    saveNetwork();
                    break;
                }
                case Command::ClearNetwork:
                    try {
                        network.finish();
                        if (auto store = openNetworkDb())
                            store->clear();
                        network.clearPending();
                        networkError.clear();
                    } catch (...) {
                        networkError = L"无法清除流量记录";
                    }
                    pollNetwork(latest.sleeping);
                    break;
                case Command::Stop:
                    network.finish();
                    saveNetwork(false);
                    consume();
                    persist();
                    shutdownSaved_ = network.samples().empty() && network.incomplete().empty();
                    if (!shutdownSaved_ && stopAttempts++ == 0) {
                        send({Command::Stop});
                        break;
                    }
                    stop = true;
                    break;
                }
            } catch (const std::exception &e) {
                error = L"记录保存失败：" + wide(e.what());
                auto data = new Snapshot;
                data->day = localDay(utcNow());
                data->error = error;
                data->request = command.request;
                if (!PostMessageW(target_, WM_SNAPSHOT, 0, reinterpret_cast<LPARAM>(data)))
                    delete data;
                if (command.kind == Command::Stop) {
                    if (++stopAttempts < 2) {
                        Sleep(100);
                        send({Command::Stop});
                    } else {
                        stop = true;
                    }
                }
            }
        }
    } catch (const std::exception &e) {
        alive_ = false;
        auto data = new Snapshot;
        data->day = localDay(utcNow());
        data->error = L"无法打开数据文件：" + wide(e.what());
        if (!PostMessageW(target_, WM_SNAPSHOT, 0, reinterpret_cast<LPARAM>(data)))
            delete data;
    }
    if (SUCCEEDED(apartment))
        CoUninitialize();
    std::lock_guard lock(mutex_);
    alive_ = false;
    queue_.clear();
}
} // namespace tt
