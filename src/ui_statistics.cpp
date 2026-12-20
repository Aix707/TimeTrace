#include "ui.h"
#include <algorithm>

namespace tt {
namespace {
namespace theme = ui::theme;
namespace size = ui::metrics;
std::wstring displayDay(const std::string &day, bool weekday = true) {
    auto date = std::to_wstring(std::stoi(day.substr(5, 2))) + L"月" +
                std::to_wstring(std::stoi(day.substr(8, 2))) + L"日";
    if (!weekday)
        return date;
    const wchar_t *names[] = {L"周一", L"周二", L"周三", L"周四", L"周五", L"周六", L"周日"};
    int n = 0;
    while (n < 6 && shiftDay(weekStart(day), n) != day)
        ++n;
    return date + L"  " + names[n];
}
std::wstring usageLabel(const std::string &day, bool weekly) {
    bool current =
        weekly ? weekStart(day) == weekStart(localDay(utcNow())) : day == localDay(utcNow());
    return weekly ? (current ? L"本周用时" : L"当周用时") : (current ? L"今日用时" : L"当日用时");
}
} // namespace
void Ui::drawPeriod(ui::Canvas &c, float x, float right) {
    constexpr float top = size::periodTop;
    segments(c, {right - 176, top, right, top + size::control}, {L"按天", L"按周"}, weekly_ ? 1 : 0,
             301);
    std::wstring period = weekly_ ? displayDay(weekStart(day_), false) + L" — " +
                                        displayDay(shiftDay(weekStart(day_), 6), false)
                                  : displayDay(day_);
    bool current =
        weekly_ ? weekStart(day_) == weekStart(localDay(utcNow())) : day_ == localDay(utcNow());
    if (current)
        period = (weekly_ ? L"本周 · " : L"今日 · ") + period;
    float dateWidth = weekly_ ? 320.0f : 276.0f, dateLeft = (x + right - dateWidth) / 2;
    auto arrow = [&](D2D1_RECT_F r, bool next) {
        bool enabled = !next || (weekly_ ? weekStart(day_) < weekStart(localDay(utcNow()))
                                         : day_ < localDay(utcNow()));
        if (hovered(r) && enabled)
            c.fill(r, theme::hover, size::radius);
        c.symbol(next ? L'\xE76C' : L'\xE76B', r, size::body,
                 enabled ? theme::secondary : 0xC7C7CC);
        hits_.push_back({r, enabled ? (next ? 304 : 303) : 0, {}});
    };
    arrow({dateLeft - size::control, top, dateLeft, top + size::control}, false);
    c.text(period, {dateLeft, top, dateLeft + dateWidth, top + size::control}, size::body,
           theme::secondary, 400, DWRITE_TEXT_ALIGNMENT_CENTER);
    hits_.push_back({{dateLeft, top, dateLeft + dateWidth, top + size::control}, 305, {}});
    arrow({dateLeft + dateWidth, top, dateLeft + dateWidth + size::control, top + size::control},
          true);
}
void Ui::drawChart(ui::Canvas &c, float x, float right, float top, float bottom, Millis total) {
    float chartRight = right - 80;
    Millis peak = 3600000;
    for (auto value : snapshot_.buckets)
        peak = std::max(peak, value);
    Millis unit = peak <= 3600000 ? 1800000 : 3600000;
    peak = ((peak + unit - 1) / unit) * unit;
    for (int i = 0; i < 3; ++i) {
        float y = top + (bottom - top) * i / 2;
        c.line(x, y, chartRight, y, theme::separator);
        auto value = peak * (2 - i) / 2;
        auto label = !value                 ? L"0"
                     : value % 3600000 == 0 ? std::to_wstring(value / 3600000) + L"小时"
                                            : std::to_wstring(value / 60000) + L"分钟";
        c.text(label, {chartRight + size::gap, y - 14, right, y + 14}, size::body, theme::tertiary);
    }
    int count = weekly_ ? 7 : 24;
    float step = (chartRight - x) / count;
    float bar = std::min(weekly_ ? 32.0f : 18.0f, step * .48f);
    for (int i = 0; i < count; ++i) {
        auto value = i < static_cast<int>(snapshot_.buckets.size()) ? snapshot_.buckets[i] : 0;
        float h = (bottom - top) * static_cast<float>(value) / peak;
        float bx = x + i * step + (step - bar) / 2;
        if (value)
            c.fill({bx, bottom - std::max(2.0f, h), bx + bar, bottom}, theme::blue, 2);
        if (weekly_) {
            const wchar_t *days[] = {L"周一", L"周二", L"周三", L"周四", L"周五", L"周六", L"周日"};
            c.text(days[i], {x + i * step, bottom + 8, x + (i + 1) * step, bottom + 36}, size::body,
                   theme::tertiary, 400, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else if (i % 6 == 0)
            c.text(std::to_wstring(i) + L"时",
                   {x + i * step, bottom + 8, x + i * step + 48, bottom + 36}, size::body,
                   theme::tertiary);
    }
    if (!weekly_)
        c.text(L"24时", {chartRight - 48, bottom + 8, chartRight, bottom + 36}, size::body,
               theme::tertiary, 400, DWRITE_TEXT_ALIGNMENT_TRAILING);
    if (!total && page_ == static_cast<int>(ViewPage::Detail))
        c.text(L"暂无使用记录", {x, top, chartRight, bottom}, size::body, theme::tertiary, 400,
               DWRITE_TEXT_ALIGNMENT_CENTER);
}
void Ui::drawUsage(ui::Canvas &c, float x, float right, float height, Millis total) {
    drawPeriod(c, x, right);
    drawTotal(c, x, right, height * .20f, usageLabel(day_, weekly_),
              ui::durationLabel(total));
    drawChart(c, x, right, height * .36f, height * .60f - 60, total);
}
void Ui::drawTotal(ui::Canvas &c, float x, float right, float top,
                   const std::wstring &label, const std::wstring &value) {
    c.text(label, {x, top, right, top + 28}, size::body, theme::secondary, 400,
           DWRITE_TEXT_ALIGNMENT_CENTER);
    c.largeNumber(value, {x, top + 29, right, top + 104});
}
void Ui::rankingHeader(ui::Canvas &c, float x, float right, float top, int count,
                       int visible, const wchar_t *empty) {
    c.line(x, top - size::gap, right, top - size::gap, theme::separator);
    c.text(L"应用排行", {x, top, right, top + 32}, size::title, theme::text, 600);
    if (!count)
        c.text(empty, {x, top + size::rankingGap, right, top + size::rankingGap + size::row},
               size::body, theme::secondary, 400, DWRITE_TEXT_ALIGNMENT_CENTER);
    else if (visible < count)
        c.text(std::to_wstring(scroll_ + 1) + L"–" + std::to_wstring(scroll_ + visible) + L" / " +
                   std::to_wstring(count),
               {right - 150, top, right, top + 32}, size::body, theme::tertiary, 400,
               DWRITE_TEXT_ALIGNMENT_TRAILING);
}
void Ui::rankingRow(ui::Canvas &c, float x, float right, float top, const AppInfo &app,
                    const std::shared_ptr<void> &icon, const std::wstring &value, bool open) {
    const D2D1_RECT_F row{x - 8, top, right + 8, top + size::row};
    if (open && hovered(row))
        c.fill(row, theme::hover, size::radius);
    applicationIcon(c, icon, {x, top + 16, x + size::icon, top + 16 + size::icon});
    c.text(app.name, {x + 52, top, x + std::min(276.0f, (right - x) * .33f), top + size::row},
           size::body);
    c.text(value, {right - 144, top, right - (open ? 28 : 0), top + size::row}, size::body, theme::text, 600,
           DWRITE_TEXT_ALIGNMENT_TRAILING);
    if (open) {
        c.symbol(L'\xE76C', {right - 16, top + 16, right + 4, top + 48}, size::body, theme::tertiary);
        hits_.push_back({row, 211, app.id});
    }
}
void Ui::drawOverview(ui::Canvas &c, float x, float right, float height) {
    drawUsage(c, x, right, height, snapshot_.total);
    const float listTop = rankingTop(height);
    const int count = rankingCount();
    int capacity = listCapacity(height);
    scroll_ = std::clamp(scroll_, 0, std::max(0, count - capacity));
    const int rows = std::min(count - scroll_, capacity);
    rankingHeader(c, x, right, listTop, count, rows, L"暂无用时记录");
    const UINT32 palette[] = {theme::blue,   theme::green, theme::indigo,
                              theme::orange, theme::pink,  theme::purple};
    int index = 0, visible = 0;
    float y = listTop + size::rankingGap;
    for (const auto &row : snapshot_.apps) {
        if (row.used <= 0)
            continue;
        int n = index++;
        if (n < scroll_)
            continue;
        if (visible >= capacity)
            break;
        rankingRow(c, x, right, y, row.app, row.icon, formatDuration(row.used), true);
        float trackLeft = x + std::min(300.0f, (right - x) * .36f), trackRight = right - 160;
        float fraction = static_cast<float>(row.used) / std::max<Millis>(snapshot_.total, 1);
        if (trackRight > trackLeft)
            c.fill({trackLeft, y + 30,
                    trackLeft + std::max(3.0f, (trackRight - trackLeft) * fraction), y + 35},
                   palette[n % 6], 2.5f);
        if (visible + 1 < rows)
            c.line(x + 56, y + size::row, right, y + size::row, theme::separator);
        y += size::row;
        ++visible;
    }
}
void Ui::drawDetail(ui::Canvas &c, float x, float right, float height) {
    drawUsage(c, x, right, height, snapshot_.selectedTotal);
    float reminderTop = height * .60f;
    c.line(x, reminderTop - size::gap, right, reminderTop - size::gap, theme::separator);
    const auto *view = reminder(selected_);
    bool actions = view && !view->state.token.empty();
    float barTop = height - size::detailBarBottom - size::control;
    float sourceTop = reminderTop + 40 + size::preferenceRow + size::gap +
                      (actions ? size::control + size::gap : 0);
    auto firstHit = hits_.size();
    beginBody(c, {x - 1, reminderTop, right + 1, barTop - 16},
              sourceTop + 40 + size::preferenceRow);
    c.text(L"应用提醒", {x, reminderTop, right, reminderTop + 32}, size::title, theme::text, 600);
    float rowTop = reminderTop + 40;
    c.card({x, rowTop, right, rowTop + size::preferenceRow});
    if (view) {
        auto column = ui::reminderValueRect(right, reminderTop);
        column.right -= 20;
        column.bottom = reminderTop + 32;
        c.text(L"每日时长", column, size::body, theme::secondary, 400,
               DWRITE_TEXT_ALIGNMENT_CENTER);
        appReminderRow(c, *view, x, right, rowTop);
        if (actions)
            reminderActions(c, right - size::inset, rowTop + size::preferenceRow + size::gap,
                            selected_);
    } else if (selected_ != "app:unidentified") {
        c.rowText(L"尚未设置", {}, x + size::inset, rowTop, right - 180);
        button(c, ui::controlRect(right - size::inset, rowTop + 22), L"添加提醒", 207, selected_,
               true);
    }
    c.text(L"应用来源", {x, sourceTop, right, sourceTop + 32}, size::title, theme::text, 600);
    float sourceRow = sourceTop + 40;
    c.card({x, sourceRow, right, sourceRow + size::preferenceRow});
    c.rowText(std::to_wstring(snapshot_.members.size()) + L" 个来源", {}, x + size::inset,
              sourceRow, right - 160);
    if (!snapshot_.members.empty()) {
        auto action = ui::controlRect(right - size::inset, sourceRow + 22, size::compactWidth);
        linkButton(c, action, L"管理", 217, selected_, false, true);
    }
    endBody(c, firstHit);
    const AppRow *chosen = snapshot_.selected.app.id == selected_ ? &snapshot_.selected : nullptr;
    AppRow fallback;
    if (!chosen)
        for (const auto &app : snapshot_.catalog)
            if (app.id == selected_) {
                fallback.app = app;
                chosen = &fallback;
                break;
            }
    linkButton(c, ui::controlRect(x + size::compactWidth, barTop, size::compactWidth), L"返回",
               100);
    applicationIcon(c, chosen ? chosen->icon : nullptr,
                    {x + 96, barTop + 2, x + 128, barTop + 34});
    c.text(chosen ? chosen->app.name : L"应用详情",
           {x + 144, barTop, right - 276, barTop + size::control}, size::title, theme::text, 600);
    button(c, ui::controlRect(right - size::actionWidth - size::gap, barTop), L"重命名", 212,
           selected_);
    if (selected_ != "app:unidentified" &&
        std::any_of(snapshot_.catalog.begin(), snapshot_.catalog.end(), [&](const auto &app) {
            return app.id != selected_ && app.id != "app:unidentified" && app.hasUsage;
        }))
        button(c, ui::controlRect(right, barTop), L"合并记录", 213, selected_);
}
} // namespace tt
