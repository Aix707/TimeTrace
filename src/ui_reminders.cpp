#include "ui.h"
#include "ui_prompts.h"
#include <algorithm>
#include <map>
#include <tuple>

namespace tt {
namespace {
namespace theme = ui::theme;
namespace size = ui::metrics;
std::wstring appState(const ReminderView &view) {
    if (view.state.muted)
        return L"今日静默";
    if (view.state.notified)
        return L"已提醒";
    return view.state.next > 0 ? L"已延后" : L"";
}
} // namespace

const ReminderView *Ui::reminder(const std::string &app) const {
    for (const auto &view : snapshot_.reminders)
        if (app.empty() ? view.rule.kind == ReminderKind::Device
                        : view.rule.kind == ReminderKind::App && view.rule.app == app)
            return &view;
    return nullptr;
}
void Ui::reminderActions(ui::Canvas &c, float right, float top, const std::string &app) {
    button(c, ui::controlRect(right - size::actionWidth - size::gap, top, size::wideWidth),
           L"再使用 5 分钟后提醒", 209, app);
    linkButton(c, ui::controlRect(right, top), L"今日不再提醒", 210, app);
}
void Ui::appReminderRow(ui::Canvas &c, const ReminderView &view, float x, float right, float top) {
    auto state = appState(view);
    if (!view.state.muted && !view.state.notified && view.state.next > 0)
        state = L"再用 " + formatDuration(std::max<Millis>(0, view.state.next - view.used)) + L"后提醒";
    c.rowText(L"今日已用 " + formatDuration(view.used), state, x + size::inset, top, right - 300);
    linkButton(c, ui::reminderValueRect(right, top + 22), formatDuration(view.rule.threshold), 207,
               view.rule.app, false, true);
    linkButton(c, ui::controlRect(right - size::inset, top + 22, size::compactWidth), L"删除", 208,
               view.rule.app, true);
}

void Ui::setSnapshot(Snapshot snapshot) {
    snapshot_ = std::move(snapshot);
    reminderRows_.clear();
    if (!remindersReady())
        return;

    std::map<std::string_view, ReminderRow> byId;
    for (size_t i = 0; i < snapshot_.reminders.size(); ++i) {
        const auto &rule = snapshot_.reminders[i].rule;
        if (rule.kind == ReminderKind::App)
            byId[rule.app].usage = i;
    }
    for (size_t i = 0; i < snapshot_.network.reminders.size(); ++i)
        byId[snapshot_.network.reminders[i].app.id].traffic = i;
    reminderRows_.reserve(byId.size());
    for (const auto &item : byId)
        reminderRows_.push_back(item.second);
    std::ranges::sort(reminderRows_, [&](const auto &a, const auto &b) {
        const auto first = appReminder(a), second = appReminder(b);
        return std::tie(first.name(), first.id()) < std::tie(second.name(), second.id());
    });
}

Ui::AppReminder Ui::appReminder(const ReminderRow &row) const {
    return {row.usage ? &snapshot_.reminders[*row.usage] : nullptr,
            row.traffic ? &snapshot_.network.reminders[*row.traffic] : nullptr};
}

void Ui::reminderValue(ui::Canvas &c, float right, float row, int action,
                       std::wstring current, std::wstring setting, const std::string &app) {
    auto rect = ui::controlRect(right, row + size::centeredControl, size::reminderColumn);
    const bool configured = !setting.empty();
    const auto label = linkControl(c, rect, action, app, false, configured);
    if (!configured) {
        rect.right -= 20;
        c.text(current.empty() ? L"—" : current, rect, size::body,
               action ? theme::blue : theme::secondary, 400, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }

    const float slash = label.left + (setting.size() > 12 ? 80.0f : 122.0f);
    c.text(current, {label.left, label.top, slash, label.bottom}, size::body,
           theme::secondary, 400, DWRITE_TEXT_ALIGNMENT_TRAILING);
    c.text(L"/", {slash, label.top, slash + 16, label.bottom}, size::body,
           theme::tertiary, 400, DWRITE_TEXT_ALIGNMENT_CENTER);
    c.text(setting, {slash + 16, label.top, label.right, label.bottom}, size::body, theme::blue);
}

void Ui::drawReminders(ui::Canvas &c, float x, float right, float height) {
    constexpr float rest = size::preferenceTop;
    const bool ready = remindersReady();
    const bool trafficReady = ready && !snapshot_.network.reminderReadFailed;
    const int header = reminderRows_.empty() ? 0 : size::control;
    const int rows = std::max<int>(1, static_cast<int>(reminderRows_.size()));
    const float bottom = static_cast<float>(size::appReminderTop + size::sectionHeader + header +
                                            rows * size::preferenceRow);
    const int previousScroll = bodyScroll_;
    if (ready && reminderSection_ != ReminderSection::None) {
        if (reminderSection_ == ReminderSection::Traffic)
            bodyScroll_ = size::trafficReminderTop - size::preferenceTop;
        else if (reminderSection_ == ReminderSection::Apps)
            bodyScroll_ = size::appReminderTop - size::preferenceTop;
        reminderSection_ = ReminderSection::None;
    }

    const auto firstHit = hits_.size();
    beginBody(c, {x - 1, rest, right + 1, height - size::rankingBottom}, bottom);
    const float left = x + size::inset, actions = right - size::inset;
    const auto *device = ready ? reminder({}) : nullptr;
    if (device && device->rule.enabled && !device->state.token.empty())
        reminderActions(c, actions, rest);

    auto globalRow = [&](float section, const wchar_t *title, const wchar_t *label, bool enabled,
                         int toggleAction, int editAction, std::wstring current,
                         std::wstring setting) {
        const auto row = preferenceSection(c, x, right, section, title, 1);
        const auto valueRight = actions - size::toggleColumn;
        c.rowText(label, {}, left, row, valueRight - size::reminderColumn - size::gap);
        reminderValue(c, valueRight, row, editAction, std::move(current), std::move(setting));
        preferenceToggle(c, actions, row, enabled, toggleAction);
    };
    globalRow(rest, L"休息提醒", L"连续使用", device && device->rule.enabled,
              device ? 214 : 0, device ? 215 : 0,
              device ? formatDuration(device->used) : L"",
              device ? L"每" + formatDuration(device->rule.threshold) : L"");

    const auto &total = snapshot_.network.totalReminder;
    globalRow(size::trafficReminderTop, L"流量提醒", L"每日总流量",
              trafficReady && total.rule.enabled, trafficReady ? 225 : 0, trafficReady ? 224 : 0,
              trafficReady ? formatNetworkBytes(total.used)
                           : ready ? L"读取失败" : L"",
              trafficReady ? formatNetworkThreshold(total.rule.threshold) : L"");

    auto row = preferenceSection(c, x, right, size::appReminderTop, L"应用提醒", rows, header);
    if (ready)
        button(c, ui::controlRect(actions, size::appReminderTop), L"添加应用", 216);
    if (reminderRows_.empty()) {
        c.rowText(ready ? L"尚未添加应用" : L"正在读取…", {}, left, row, actions);
    } else {
        const float usageRight = actions - size::reminderColumn - size::gap;
        const float identityRight = usageRight - size::reminderColumn - size::gap;
        for (const auto &[column, heading] :
             {std::pair{usageRight, L"用时"}, std::pair{actions, L"流量"}})
            c.text(heading, ui::controlRect(column - 10, row - header, size::reminderColumn),
                   size::body, theme::secondary, 400, DWRITE_TEXT_ALIGNMENT_CENTER);
        for (const auto &entry : reminderRows_) {
            const auto app = appReminder(entry);
            if (app.usage) {
                const D2D1_RECT_F identity{x + 8, row + 4, identityRight,
                                          row + size::preferenceRow - 4};
                if (hovered(identity))
                    c.fill(identity, theme::hover, size::radius);
                hits_.push_back({identity, 211, app.id()});
            }
            auto icon = app.usage ? app.usage->icon : nullptr;
            if (!icon && app.traffic)
                icon = app.traffic->icon;
            const float iconTop = row + (size::preferenceRow - size::icon) / 2;
            applicationIcon(c, icon, {left, iconTop, left + size::icon, iconTop + size::icon});
            c.text(app.name(),
                   {left + size::icon + size::gap, row, identityRight, row + size::preferenceRow});
            reminderValue(c, usageRight, row, 207,
                          app.usage ? formatDuration(app.usage->used) : L"",
                          app.usage ? formatDuration(app.usage->rule.threshold) : L"", app.id());
            reminderValue(c, actions, row, trafficReady ? 224 : 0,
                          app.traffic ? formatNetworkBytes(app.traffic->used) : L"",
                          app.traffic ? formatNetworkThreshold(app.traffic->rule.threshold) : L"",
                          app.id());
            row += size::preferenceRow;
        }
    }
    endBody(c, firstHit);
    if (bodyScroll_ != previousScroll)
        refreshVisibleIcons();
}

void Ui::submitReminder(const ui::Prompt &prompt, std::string app, bool enabled, int64_t rule) {
    Command command;
    if (prompt.network) {
        command.kind = prompt.removed ? Command::RemoveNetworkRule : Command::SetNetworkRule;
        command.value = prompt.bytes;
    } else {
        command.kind = prompt.removed ? Command::RemoveReminder : Command::SetReminder;
        command.value = prompt.removed ? rule : static_cast<Millis>(prompt.result) * 60000;
    }
    command.app = std::move(app);
    command.enabled = enabled;
    service_->send(std::move(command));
    request();
}

void Ui::editReminder(const std::string &app, ReminderKind kind) {
    if (!service_ || (page_ == static_cast<int>(ViewPage::Reminders) && !remindersReady()) ||
        (kind == ReminderKind::Network && (!remindersReady() || snapshot_.network.reminderReadFailed)))
        return;
    ui::Prompt prompt;
    prompt.device = kind == ReminderKind::Device;
    prompt.network = kind == ReminderKind::Network;
    bool enabled = true;
    int64_t ruleId{};
    if (prompt.network) {
        const auto &rules = snapshot_.network.reminders;
        const auto found = std::ranges::find_if(rules, [&](const auto &row) { return row.app.id == app; });
        if (app.empty()) {
            const auto &total = snapshot_.network.totalReminder;
            prompt.appName = L"每日总流量";
            prompt.bytes = total.rule.threshold;
            enabled = total.rule.enabled;
            if (total.notified)
                prompt.reminderStatus = L"已提醒";
        } else if (found != rules.end()) {
            prompt.appName = found->app.name;
            prompt.bytes = found->rule.threshold;
            prompt.canRemove = true;
            enabled = found->rule.enabled;
            if (found->notified)
                prompt.reminderStatus = L"已提醒";
        } else if (const auto *time = reminder(app)) {
            prompt.appName = time->name;
        }
    } else if (const auto *view = reminder(app)) {
        prompt.minutes = static_cast<int>(view->rule.threshold / 60000);
        prompt.appName = view->name;
        prompt.canRemove = !prompt.device;
        enabled = view->rule.enabled;
        ruleId = view->rule.id;
        if (!prompt.device)
            prompt.reminderStatus = appState(*view);
        else if (view->state.muted)
            prompt.reminderStatus = L"今日静默";
        else if (view->state.notified)
            prompt.reminderStatus = L"已提醒";
        else if (enabled && snapshot_.usageEnabled && view->state.next > view->used)
            prompt.reminderStatus = L"还需 " + formatDuration(view->state.next - view->used) + L"后提醒";
    } else if (prompt.device) {
        prompt.appName = L"休息提醒";
    } else if (snapshot_.selected.app.id == app) {
        prompt.appName = snapshot_.selected.app.name;
    } else {
        const auto &rows = snapshot_.network.reminders;
        if (auto row = std::ranges::find_if(rows, [&](const auto &entry) { return entry.app.id == app; });
            row != rows.end())
            prompt.appName = row->app.name;
    }
    if (!prompt.appName.empty() && ui::showPrompt(window_, prompt))
        submitReminder(prompt, app, enabled, ruleId);
}
void Ui::addAppReminder() {
    if (!service_ || !remindersReady())
        return;
    if (!snapshot_.network.reminderChoicesLoaded) {
        pendingReminderChoices_ = true;
        request();
        return;
    }
    ui::Prompt prompt;
    prompt.kind = ui::Prompt::AddReminder;
    for (const auto &candidate : snapshot_.network.reminderChoices) {
        if (!reminder(candidate.id))
            prompt.choices.push_back(candidate);
        if (!snapshot_.network.reminderReadFailed &&
            std::ranges::none_of(snapshot_.network.reminders,
                                [&](const auto &row) { return row.app.id == candidate.id; }))
            prompt.trafficChoices.push_back(candidate);
    }
    if (prompt.choices.empty() && prompt.trafficChoices.empty()) {
        MessageBoxW(window_, L"暂无可添加的应用。", L"应用提醒", MB_ICONINFORMATION);
        return;
    }
    prompt.network = prompt.choices.empty();
    if (ui::showPrompt(window_, prompt))
        submitReminder(prompt, std::move(prompt.target), true);
}
} // namespace tt
