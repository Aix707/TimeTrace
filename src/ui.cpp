#include "ui.h"
#include "version.h"
#include "ui_canvas.h"
#include "ui_prompts.h"
#include <algorithm>
#include <cmath>
#include <dwmapi.h>
#include <optional>
#include <shellapi.h>
#include <utility>
#include <wincodec.h>
#include <windowsx.h>

namespace tt {
using Microsoft::WRL::ComPtr;
namespace {
using ui::Canvas;
using ui::color;
using ui::Prompt;
using ui::showPrompt;
namespace theme = ui::theme;
namespace size = ui::metrics;
constexpr int usagePage = static_cast<int>(ViewPage::Usage), remindersPage = static_cast<int>(ViewPage::Reminders),
              settingsPage = static_cast<int>(ViewPage::Settings), detailPage = static_cast<int>(ViewPage::Detail),
              networkPage = static_cast<int>(ViewPage::Network);
constexpr int firstNavigation = 100;
constexpr int navigation[]{usagePage, networkPage, remindersPage, settingsPage};
constexpr int navigationCount = static_cast<int>(std::size(navigation));
} // namespace
Ui::Ui(Service *service, HWND host, std::filesystem::path directory)
    : service_(service), host_(host), directory_(std::move(directory)), day_(localDay(utcNow())) {
    auto icon =
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, LR_SHARED);
    if (icon)
        appIcon_ = std::shared_ptr<void>(icon, [](void *) {});
}
Ui::~Ui() {
    close();
}
void Ui::factories() {
    if (!factory_)
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf());
    if (!textFactory_)
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown **>(textFactory_.GetAddressOf()));
}
void Ui::show(ReminderSection section) {
    if (section != ReminderSection::None) {
        reminderSection_ = section;
        pendingMerge_.clear();
        pendingMembers_.clear();
        page_ = remindersPage;
        scroll_ = bodyScroll_ = 0;
        pendingReminderChoices_ = false;
        focus_ = -1;
    }
    if (window_) {
        ShowWindow(window_, SW_RESTORE);
        SetForegroundWindow(window_);
        request();
        return;
    }
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = proc;
    wc.lpszClassName = L"TimeTrace.Window";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(appIcon_.get());
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);
    auto dpi = GetDpiForSystem();
    window_ = CreateWindowExW(0, wc.lpszClassName, L"TimeTrace · 屏幕时间", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1140, dpi, 96),
                              MulDiv(810, dpi, 96), nullptr, nullptr, wc.hInstance, this);
    if (!window_)
        return;
    BOOL dark = FALSE;
    DwmSetWindowAttribute(window_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    COLORREF border = RGB(229, 229, 234);
    DwmSetWindowAttribute(window_, DWMWA_BORDER_COLOR, &border, sizeof(border));
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(window_, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    MARGINS margins{1, 1, 1, 1};
    DwmExtendFrameIntoClientArea(window_, &margins);
    // Recalculate after WM_NCCREATE installed our instance. The first sizing pass
    // happens earlier and otherwise leaves the standard caption's client inset.
    SetWindowPos(window_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    ShowWindow(window_, SW_SHOW);
    UpdateWindow(window_);
    request();
}
void Ui::close() {
    if (window_)
        DestroyWindow(window_);
}
void Ui::update(Snapshot s) {
    if (!s.request && !s.error.empty()) {
        serviceError_ = std::move(s.error);
        if (visible())
            InvalidateRect(window_, nullptr, FALSE);
        return;
    }
    if (!window_ || (s.request && s.request != request_))
        return;
    if (s.request)
        serviceError_.clear();
    setSnapshot(std::move(s));
    if (page_ == detailPage && !snapshot_.selected.app.id.empty())
        selected_ = snapshot_.selected.app.id;
    std::string readyMerge;
    if (!pendingMerge_.empty() && snapshot_.mergeFor == pendingMerge_)
        readyMerge = std::exchange(pendingMerge_, {});
    std::string readyMembers;
    if (!pendingMembers_.empty() && snapshot_.memberIcons &&
        snapshot_.selected.app.id == pendingMembers_)
        readyMembers = std::exchange(pendingMembers_, {});
    const bool choicesReady = pendingReminderChoices_ && snapshot_.network.reminderChoicesLoaded;
    if (choicesReady || !snapshot_.error.empty())
        pendingReminderChoices_ = false;
    std::erase_if(paintCache_.icons, [](const auto &item) { return item.first.use_count() == 1; });
    refreshVisibleIcons();
    if (visible())
        InvalidateRect(window_, nullptr, FALSE);
    if (!readyMerge.empty())
        promptApp(readyMerge, true);
    if (!readyMembers.empty())
        promptMembers(readyMembers);
    if (choicesReady && page_ == remindersPage)
        addAppReminder();
}
int Ui::listCapacity(float height) const {
    if (page_ == detailPage)
        return 1;
    if (page_ == settingsPage)
        return 0;
    const auto rows = page_ == remindersPage
        ? (height - size::preferenceTop) / size::preferenceRow
        : (height - rankingTop(height) - size::rankingGap - size::rankingBottom) / size::row;
    return std::clamp(static_cast<int>(rows), 1, 64);
}
float Ui::rankingTop(float height) const {
    return page_ == networkPage ? std::max<float>(size::networkRankMin, size::networkSummary(height) + 161)
                                : height * .60f;
}
int Ui::rankingCount() const {
    if (page_ == networkPage)
        return snapshot_.page == ViewPage::Network && snapshot_.day == day_ && snapshot_.weekly == weekly_
            ? static_cast<int>(snapshot_.network.apps.size()) : 0;
    return static_cast<int>(std::ranges::count_if(snapshot_.apps, [](const auto &row) {
        return row.used > 0;
    }));
}
std::vector<std::string> Ui::visibleIconApps() const {
    std::vector<std::string> apps;
    if (!window_)
        return apps;
    if (page_ == detailPage) {
        if (!selected_.empty())
            apps.push_back(selected_);
        return apps;
    }
    if (page_ == settingsPage || ((page_ == usagePage || page_ == networkPage) &&
                       (snapshot_.day != day_ || snapshot_.weekly != weekly_)))
        return apps;
    RECT client{};
    GetClientRect(window_, &client);
    const auto height = client.bottom * 96.0f / GetDpiForWindow(window_);
    const auto capacity = listCapacity(height);
    if (page_ == remindersPage) {
        const float top = static_cast<float>(size::preferenceTop + bodyScroll_);
        const float bottom = height - size::rankingBottom + bodyScroll_;
        float y = size::firstAppReminderRow;
        for (const auto &row : reminderRows_) {
            if (y < bottom && y + size::preferenceRow > top)
                apps.push_back(appReminder(row).id());
            y += size::preferenceRow;
        }
    } else if (page_ == networkPage) {
        for (const auto &row : snapshot_.network.apps)
            apps.push_back(row.app.id);
    } else {
        for (const auto &row : snapshot_.apps)
            if (row.used > 0)
                apps.push_back(row.app.id);
    }
    if (page_ != remindersPage) {
        auto offset = std::clamp(scroll_, 0, std::max(0, static_cast<int>(apps.size()) - capacity));
        apps.erase(apps.begin(), apps.begin() + offset);
        if (apps.size() > static_cast<size_t>(capacity))
            apps.resize(capacity);
    }
    std::sort(apps.begin(), apps.end());
    apps.erase(std::unique(apps.begin(), apps.end()), apps.end());
    return apps;
}
void Ui::refreshVisibleIcons() {
    if (!window_)
        return;
    RECT client{};
    GetClientRect(window_, &client);
    auto capacity =
        static_cast<size_t>(listCapacity(client.bottom * 96.0f / GetDpiForWindow(window_)));
    if (capacity != requestedIconCount_ || visibleIconApps() != requestedIconApps_)
        request();
}
void Ui::request() {
    if (!service_ || !visible())
        return;
    if (followToday_)
        day_ = localDay(utcNow());
    Command c;
    c.kind = Command::Query;
    c.request = ++request_;
    c.day = day_;
    c.weekly = weekly_;
    c.page = static_cast<ViewPage>(page_);
    c.reminderChoices = page_ == remindersPage && pendingReminderChoices_;
    c.mergeFor = pendingMerge_;
    c.memberIcons = !pendingMembers_.empty();
    if (page_ == detailPage)
        c.app = selected_;
    RECT client{};
    GetClientRect(window_, &client);
    c.iconCount =
        static_cast<size_t>(listCapacity(client.bottom * 96.0f / GetDpiForWindow(window_)));
    c.iconApps = visibleIconApps();
    requestedIconApps_ = c.iconApps;
    requestedIconCount_ = c.iconCount;
    service_->send(std::move(c));
}
void Ui::paint() {
    PAINTSTRUCT ps{};
    BeginPaint(window_, &ps);
    factories();
    if (!factory_ || !textFactory_) {
        EndPaint(window_, &ps);
        return;
    }
    RECT r{};
    GetClientRect(window_, &r);
    if (r.right > 0 && r.bottom > 0 && !IsIconic(window_)) {
        if (!target_) {
            auto properties = D2D1::RenderTargetProperties();
            properties.dpiX = properties.dpiY = static_cast<float>(GetDpiForWindow(window_));
            factory_->CreateHwndRenderTarget(
                properties,
                D2D1::HwndRenderTargetProperties(window_, D2D1::SizeU(r.right, r.bottom)),
                &target_);
        }
        if (target_) {
            auto extent = target_->GetSize();
            target_->BeginDraw();
            auto drawn = draw(target_.Get(), extent.width, extent.height);
            auto ended = target_->EndDraw();
            if (FAILED(drawn) || FAILED(ended)) {
                paintCache_.resetTarget();
                target_.Reset();
            }
        }
    }
    EndPaint(window_, &ps);
}
int Ui::hitAt(float x, float y) const {
    for (size_t i = 0; i < hits_.size(); ++i) {
        const auto &hit = hits_[i];
        const auto &r = hit.rect;
        if (hit.contentBottom > 0 && r.bottom - r.top < hit.contentBottom - hit.contentTop - .01f)
            continue;
        if (hits_[i].action && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom)
            return static_cast<int>(i);
    }
    return -1;
}
bool Ui::hovered(D2D1_RECT_F rect) const {
    if (bodyDrawing_ && (pointer_.y - bodyScroll_ < bodyViewport_.top ||
                         pointer_.y - bodyScroll_ >= bodyViewport_.bottom))
        return false;
    return pointer_.x >= rect.left && pointer_.x <= rect.right && pointer_.y >= rect.top &&
           pointer_.y <= rect.bottom;
}
void Ui::button(Canvas &c, D2D1_RECT_F r, const std::wstring &label, int action, std::string app,
                bool primary, bool danger) {
    bool hover = hovered(r);
    if (primary)
        c.fill(r, hover ? 0x006BE0 : theme::blue, size::radius);
    else {
        if (hover)
            c.fill(r, danger ? theme::redTint : theme::hover, size::radius);
        c.outline(r, theme::border, size::radius);
    }
    c.text(label, r, size::body,
           primary  ? theme::surface
           : danger ? theme::red
                    : theme::text,
           400, DWRITE_TEXT_ALIGNMENT_CENTER);
    hits_.push_back({r, action, std::move(app)});
}
void Ui::segments(Canvas &c, D2D1_RECT_F r, const std::vector<std::wstring> &labels, int selected,
                  int firstAction) {
    c.fill(r, theme::track, size::radius);
    float step = (r.right - r.left) / labels.size();
    for (size_t i = 0; i < labels.size(); ++i) {
        D2D1_RECT_F item{r.left + step * i + 3, r.top + 3, r.left + step * (i + 1) - 3,
                         r.bottom - 3};
        if (static_cast<int>(i) == selected) {
            c.fill({item.left, item.top + 1, item.right, item.bottom + 1}, 0xDDDEE3, 6);
            c.fill(item, theme::surface, 6);
        }
        c.text(labels[i], item, size::body,
               static_cast<int>(i) == selected ? theme::blue : theme::secondary,
               static_cast<int>(i) == selected ? 600 : 400, DWRITE_TEXT_ALIGNMENT_CENTER);
        hits_.push_back({item, firstAction + static_cast<int>(i), {}, 0, 0,
                         firstAction == 100 ? Hit::Navigation : Hit::Control});
    }
}
void Ui::linkButton(Canvas &c, D2D1_RECT_F r, const std::wstring &label, int action,
                    std::string app, bool danger, bool disclosure) {
    auto labelRect = linkControl(c, r, action, std::move(app), danger, disclosure);
    c.text(label, labelRect, size::body, danger ? theme::red : theme::blue, 400,
           DWRITE_TEXT_ALIGNMENT_CENTER);
}
D2D1_RECT_F Ui::linkControl(Canvas &c, D2D1_RECT_F r, int action, std::string app,
                           bool danger, bool disclosure) {
    if (action && hovered(r))
        c.fill(r, danger ? theme::redTint : theme::hover, size::radius);
    auto labelRect = r;
    if (disclosure) {
        labelRect.right -= 20;
        c.symbol(L'\xE76C', {r.right - 20, r.top, r.right - 4, r.bottom}, size::body,
                 theme::tertiary);
    }
    if (action)
        hits_.push_back({r, action, std::move(app)});
    return labelRect;
}
void Ui::toggle(Canvas &c, D2D1_RECT_F r, bool enabled, int action) {
    c.fill(r, enabled ? theme::green : 0xD1D1D6, 12);
    c.circle(enabled ? r.right - 12 : r.left + 12, (r.top + r.bottom) / 2, 9, theme::surface);
    if (action)
        hits_.push_back({{r.left - 12, r.top - 6, r.right + 8, r.bottom + 6}, action, {}});
}
void Ui::applicationIcon(Canvas &c, const std::shared_ptr<void> &icon, D2D1_RECT_F r) {
    if (c.icon(icon, r))
        return;
    c.symbol(L'\xE8A5', r, size::title, theme::tertiary);
}
float Ui::preferenceSection(Canvas &c, float x, float right, float top, const wchar_t *title,
                            int rows, int header) {
    c.text(title, {x, top, right, top + size::control}, size::title, theme::text, 600);
    const float card = top + size::sectionHeader;
    const float firstRow = card + header;
    c.card({x, card, right, firstRow + rows * size::preferenceRow});
    for (int i = header ? 0 : 1; i < rows; ++i) {
        const float y = firstRow + i * size::preferenceRow;
        c.line(x + size::inset, y, right - size::inset, y, theme::separator);
    }
    return firstRow;
}
void Ui::beginBody(Canvas &c, D2D1_RECT_F viewport, float contentBottom) {
    bodyDrawing_ = true;
    bodyViewport_ = viewport;
    bodyScrollMax_ = static_cast<int>(std::max(0.0f, std::ceil(contentBottom - viewport.bottom)));
    bodyScroll_ = std::clamp(bodyScroll_, 0, bodyScrollMax_);
    c.rt->PushAxisAlignedClip(viewport, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    c.rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -static_cast<float>(bodyScroll_)));
    pointer_.y += bodyScroll_;
}
void Ui::endBody(Canvas &c, size_t firstHit) {
    bodyDrawing_ = false;
    pointer_.y -= bodyScroll_;
    c.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    c.rt->PopAxisAlignedClip();
    for (auto i = firstHit; i < hits_.size(); ++i) {
        auto &hit = hits_[i];
        hit.contentTop = hit.rect.top;
        hit.contentBottom = hit.rect.bottom;
        hit.rect.top = std::max(hit.rect.top - bodyScroll_, bodyViewport_.top);
        hit.rect.bottom = std::min(hit.rect.bottom - bodyScroll_, bodyViewport_.bottom);
    }
    if (bodyScrollMax_) {
        if (bodyScroll_)
            c.line(bodyViewport_.left + 1, bodyViewport_.top, bodyViewport_.right - 1,
                   bodyViewport_.top, theme::separator);
        const auto track = bodyViewport_.bottom - bodyViewport_.top;
        const auto thumb = std::max(24.0f, track * track / (track + bodyScrollMax_));
        const auto top = bodyViewport_.top + (track - thumb) * bodyScroll_ / bodyScrollMax_;
        c.fill({bodyViewport_.right + 9, top, bodyViewport_.right + 13, top + thumb},
               theme::border, 2);
    }
}
void Ui::scrollBody(int delta) {
    bodyScroll_ = std::clamp(bodyScroll_ + delta, 0, bodyScrollMax_);
    hover_ = focus_ = -1;
    refreshVisibleIcons();
    if (window_)
        InvalidateRect(window_, nullptr, FALSE);
}
void Ui::scrollRanking(int delta, float height) {
    const int maximum = std::max(0, rankingCount() - listCapacity(height));
    const int next = std::clamp(scroll_ + delta, 0, maximum);
    if (next == scroll_)
        return;
    scroll_ = next;
    hover_ = focus_ = -1;
    refreshVisibleIcons();
    if (window_)
        InvalidateRect(window_, nullptr, FALSE);
}
void Ui::preferenceToggle(Canvas &c, float right, float top, bool enabled, int action) {
    toggle(c, {right - 44, top + 28, right, top + 52}, enabled, action);
}
void Ui::drawSettings(Canvas &c, float x, float right, float height) {
    constexpr float content = size::preferenceTop, statistics = size::settingsStatistics;
    constexpr float privacy = statistics + size::sectionHeader + 2 * size::preferenceRow + size::sectionGap;
    constexpr float bottom = privacy + size::sectionHeader + 3 * size::preferenceRow;
    auto firstHit = hits_.size();
    beginBody(c, {x - 1, content, right + 1, height - size::rankingBottom}, bottom);
    const float left = x + size::inset, actions = right - size::inset;
    auto row = preferenceSection(c, x, right, content, L"常规", 1);
    c.text(wide("TimeTrace " TIMETRACE_VERSION), {right - 180, content, right, content + size::control},
           size::body, theme::tertiary, 400, DWRITE_TEXT_ALIGNMENT_TRAILING);
    c.rowText(L"登录时启动", {}, left, row, actions - 60);
    preferenceToggle(c, actions, row, autoStart_, 203);
    row = preferenceSection(c, x, right, statistics, L"统计", 2);
    c.rowText(L"用时统计", {}, left, row, actions - 60);
    preferenceToggle(c, actions, row, snapshot_.usageEnabled, snapshot_.ready ? 204 : 0);
    row += size::preferenceRow;
    const auto &status = snapshot_.network.status;
    const bool busy = status.phase == NetworkPhase::Authorizing || status.phase == NetworkPhase::Starting;
    const bool retry = status.phase == NetworkPhase::Authorization || status.phase == NetworkPhase::Unavailable;
    c.rowText(L"网络统计", busy || retry ? ui::networkStatusText(status) : std::wstring{},
              left, row, actions - 220);
    preferenceToggle(c, actions, row, status.enabled,
                     !snapshot_.ready || busy ? 0 : status.enabled ? 221 : 220);
    if (retry)
        linkButton(c, ui::controlRect(actions - 62, row + 22),
                   status.phase == NetworkPhase::Authorization ? L"重新授权" : L"重试", 220);
    row = preferenceSection(c, x, right, privacy, L"数据与隐私", 3);
    auto privacyRow = [&](const wchar_t *label, const wchar_t *operation, int action, bool danger) {
        auto control = ui::controlRect(actions, row + size::centeredControl, size::valueWidth);
        c.rowText(label, {}, left, row, control.left - size::gap);
        button(c, control, operation, action, {}, false, danger);
        row += size::preferenceRow;
    };
    privacyRow(L"本机记录", L"打开文件夹", 205, false);
    privacyRow(L"用时记录", L"清除用时记录", 206, true);
    privacyRow(L"流量记录", L"清除流量记录", 222, true);
    endBody(c, firstHit);
}
HRESULT Ui::draw(ID2D1RenderTarget *rt, float width, float height) {
    Canvas c(rt, textFactory_.Get(), paintCache_);
    if (FAILED(c.status))
        return c.status;
    std::optional<Hit> focused;
    if (focus_ >= 0 && focus_ < static_cast<int>(hits_.size()))
        focused = hits_[focus_];
    pointer_ = {-1, -1};
    POINT cursor{};
    if (window_ && GetCursorPos(&cursor) && WindowFromPoint(cursor) == window_) {
        ScreenToClient(window_, &cursor);
        float scale = GetDpiForWindow(window_) / 96.0f;
        pointer_ = {cursor.x / scale, cursor.y / scale};
    }
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt->Clear(color(theme::surface));
    hits_.clear();
    c.icon(appIcon_, {28, 18, 60, 50});
    c.text(L"TimeTrace", {72, 16, 250, 52}, size::title, theme::text, 600,
           DWRITE_TEXT_ALIGNMENT_LEADING, 2);
    const auto selectedPage = std::ranges::find(navigation, page_ == detailPage ? usagePage : page_);
    segments(c, {width / 2 - 168, 16, width / 2 + 168, 52},
             {L"用时", L"网络", L"提醒", L"设置"}, static_cast<int>(selectedPage - navigation),
             firstNavigation);
    const wchar_t symbols[] = {L'\xE921', window_ && IsZoomed(window_) ? L'\xE923' : L'\xE922',
                               L'\xE8BB'};
    for (int i = 0; i < 3; ++i) {
        D2D1_RECT_F r{width - 146 + i * 46.0f, 14, width - 100 + i * 46.0f, 50};
        bool hover = hovered(r);
        if (hover)
            c.fill(r, i == 2 ? theme::red : theme::hover, 5);
        c.symbol(symbols[i], r, size::body, hover && i == 2 ? theme::surface : theme::text);
        hits_.push_back({r, 900 + i, {}});
    }
    float pad = std::clamp(width * .05f, 32.0f, 72.0f), x = pad, right = width - pad;
    const auto &error = serviceError_.empty() ? snapshot_.error : serviceError_;
    if (!error.empty()) {
        c.fill({pad, 65, width - pad, 91}, theme::redTint, 6);
        c.text(error, {pad + 8, 65, width - pad - 8, 91}, size::body, theme::red);
    }
    x = std::max(pad, (width - size::contentWidth) / 2);
    right = width - x;
    if (page_ == remindersPage || page_ == settingsPage || page_ == networkPage) {
        if (page_ == remindersPage) {
            drawReminders(c, x, right, height);
        } else if (page_ == settingsPage)
            drawSettings(c, x, right, height);
        else
            drawNetwork(c, x, right, height);
    } else if (page_ == detailPage)
        drawDetail(c, x, right, height);
    else
        drawOverview(c, x, right, height);
    focus_ = -1;
    if (focused) {
        auto found = std::find_if(hits_.begin(), hits_.end(),
                                  [&](const auto &hit) { return hit.sameControl(*focused); });
        if (found != hits_.end())
            focus_ = static_cast<int>(found - hits_.begin());
    }
    hover_ = hitAt(pointer_.x, pointer_.y);
    if (focus_ >= 0) {
        const auto &rect = hits_[focus_].rect;
        if (rect.bottom > rect.top)
            c.outline(rect, theme::blue, 6, 2);
    }
    return c.status;
}
void Ui::promptApp(const std::string &app, bool merge) {
    if (merge && snapshot_.mergeFor != app) {
        pendingMerge_ = app;
        request();
        return;
    }
    Prompt p;
    p.kind = merge ? Prompt::Merge : Prompt::Rename;
    if (snapshot_.selected.app.id == app) {
        p.appName = snapshot_.selected.app.name;
        p.baseUsed = snapshot_.selectedTotal;
    } else
        for (const auto &candidate : snapshot_.catalog)
            if (candidate.id == app) {
                p.appName = candidate.name;
            }
    if (merge) {
        p.mergeCandidates = std::move(snapshot_.mergeCandidates);
        snapshot_.mergeFor.clear();
        if (p.mergeCandidates.empty()) {
            MessageBoxW(window_, L"没有可合并的使用记录。", L"合并记录", MB_ICONINFORMATION);
            return;
        }
    }
    if (!showPrompt(window_, p) || !service_)
        return;
    Command command;
    command.kind = merge ? Command::Merge : Command::Rename;
    command.app = merge ? std::string{} : app;
    command.mergeApps = std::move(p.targets);
    command.name = p.text;
    if (!merge && !confirmName(app, p.text, command.confirmed))
        return;
    command.target = merge ? app : std::string{};
    service_->send(std::move(command));
    request();
}
bool Ui::confirmName(const std::string &app, const std::wstring &name, bool &confirmed) {
    for (const auto &other : snapshot_.catalog) {
        if (other.id == app || applicationNameKey(other.name) != applicationNameKey(name))
            continue;
        auto total = snapshot_.selectedTotal;
        for (const auto &row : snapshot_.apps)
            if (row.app.id == other.id)
                total += row.used;
        auto message = L"已有“" + other.name + L"”。合并后所选时段用时为 " + formatDuration(total) +
                       L"。\n合并这两个应用？";
        confirmed = MessageBoxW(window_, message.c_str(), L"合并同名应用",
                                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
        return confirmed;
    }
    return true;
}
void Ui::promptMembers(const std::string &app) {
    if (snapshot_.members.empty() || snapshot_.selected.app.id != app)
        return;
    if (!snapshot_.memberIcons) {
        pendingMembers_ = app;
        request();
        return;
    }
    Prompt p;
    p.kind = Prompt::GroupMembers;
    p.appName = snapshot_.selected.app.name;
    p.baseUsed = snapshot_.selectedTotal;
    p.members = snapshot_.members;
    if (!showPrompt(window_, p) || !service_)
        return;
    Command command;
    command.kind = p.result == 107 ? Command::Unmerge : Command::SetPrimary;
    command.app = app;
    command.target = p.target;
    if (command.kind == Command::SetPrimary) {
        auto member = std::find_if(p.members.begin(), p.members.end(),
                                   [&](const auto &row) { return row.app.id == p.target; });
        if (member == p.members.end() || !confirmName(app, member->app.name, command.confirmed))
            return;
        selected_ = p.target;
    } else {
        Prompt move;
        move.kind = Prompt::MoveMember;
        for (const auto &member : p.members)
            if (member.app.id == p.target)
                move.appName = member.app.name;
        move.choices.push_back({{}, L"独立为应用", {}});
        for (const auto &candidate : snapshot_.catalog)
            if (candidate.id != app)
                move.choices.push_back(candidate);
        for (;;) {
            if (!showPrompt(window_, move))
                return;
            if (!move.target.empty())
                break;
            bool exists = std::any_of(
                snapshot_.catalog.begin(), snapshot_.catalog.end(), [&](const auto &candidate) {
                    return applicationNameKey(candidate.name) == applicationNameKey(move.text);
                });
            if (!exists)
                break;
            MessageBoxW(window_, L"此名称已有应用。请选择该应用，或为独立应用填写其他名称。",
                        L"更改归属", MB_OK | MB_ICONINFORMATION);
            move.appName = move.text;
        }
        command.destination = move.target;
        if (move.target.empty())
            command.name = move.text;
    }
    service_->send(std::move(command));
    request();
}
void Ui::act(Hit h) {
    if (!h.action)
        return;
    hover_ = -1;
    focus_ = -1;
    if (h.action != 213)
        pendingMerge_.clear();
    if (h.action != 217)
        pendingMembers_.clear();
    if ((h.action >= firstNavigation && h.action < firstNavigation + navigationCount) ||
        h.action == 223) {
        page_ = h.action == 223 ? settingsPage : navigation[h.action - firstNavigation];
        if (page_ == settingsPage)
            autoStart_ = autoStartEnabled();
        scroll_ = 0;
        bodyScroll_ = h.action == 223 ? size::settingsStatistics - size::preferenceTop : 0;
        pendingReminderChoices_ = false;
        reminderSection_ = ReminderSection::None;
        selected_.clear();
        request();
    } else if (h.action >= 900 && h.action <= 902) {
        if (window_) {
            if (h.action == 900)
                ShowWindow(window_, SW_MINIMIZE);
            else if (h.action == 901)
                ShowWindow(window_, IsZoomed(window_) ? SW_RESTORE : SW_MAXIMIZE);
            else
                PostMessageW(window_, WM_CLOSE, 0, 0);
        }
    } else if (h.action == 203) {
        const bool saved = setAutoStart(!autoStartEnabled());
        autoStart_ = autoStartEnabled();
        if (!saved)
            MessageBoxW(window_, L"无法修改开机启动设置。", L"TimeTrace", MB_ICONWARNING);
    } else if (h.action == 204) {
        PostMessageW(host_, WM_COMMAND, MAKEWPARAM(2, !snapshot_.usageEnabled), 0);
    } else if (h.action == 205) {
        ShellExecuteW(window_, L"open", directory_.c_str(), nullptr, nullptr, SW_SHOW);
    } else if (h.action == 206 || h.action == 222) {
        const bool traffic = h.action == 222;
        if (service_ && MessageBoxW(window_, traffic ? L"清除全部流量记录？" : L"清除全部用时记录？",
                                   traffic ? L"清除流量记录" : L"清除用时记录",
                                   MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
            service_->send({traffic ? Command::ClearNetwork : Command::Clear});
            request();
        }
    } else if (h.action == 207) {
        editReminder(h.app, ReminderKind::App);
    } else if (h.action == 215) {
        editReminder({}, ReminderKind::Device);
    } else if (h.action == 216) {
        addAppReminder();
    } else if (h.action == 214) {
        if (service_ && remindersReady())
            if (auto view = reminder({})) {
                Command command;
                command.kind = Command::SetReminder;
                command.value = view->rule.threshold;
                command.enabled = !view->rule.enabled;
                service_->send(std::move(command));
                request();
            }
    } else if (h.action >= 208 && h.action <= 210) {
        if (service_)
            if (auto view = reminder(h.app)) {
                Command command;
                command.kind = h.action == 208 ? Command::RemoveReminder : Command::ActOnReminder;
                command.value = view->rule.id;
                command.action = {h.action == 209 ? ReminderAction::Snooze
                                                  : ReminderAction::MuteToday,
                                  view->rule.id, view->state.token};
                service_->send(std::move(command));
                request();
            }
    } else if (h.action == 220 || h.action == 221) {
        const bool authorize = snapshot_.network.status.phase == NetworkPhase::Authorization;
        PostMessageW(host_, WM_COMMAND, MAKEWPARAM(h.action == 220 ? 6 : 7, authorize), 0);
    } else if (h.action == 224) {
        editReminder(h.app, ReminderKind::Network);
    } else if (h.action == 225 && service_ && remindersReady() &&
               !snapshot_.network.reminderReadFailed) {
        Command command{Command::SetNetworkRule};
        const auto &rule = snapshot_.network.totalReminder.rule;
        command.value = rule.threshold;
        command.enabled = !rule.enabled;
        service_->send(std::move(command));
        request();
    } else if (h.action == 212 || h.action == 213) {
        promptApp(h.app, h.action == 213);
    } else if (h.action == 217) {
        promptMembers(h.app);
    } else if (h.action == 211) {
        selected_ = h.app;
        page_ = detailPage;
        scroll_ = 0;
        bodyScroll_ = 0;
        request();
    } else if (h.action == 301 || h.action == 302) {
        weekly_ = h.action == 302;
        scroll_ = 0;
        request();
    } else if (h.action == 303) {
        followToday_ = false;
        day_ = shiftDay(day_, weekly_ ? -7 : -1);
        scroll_ = 0;
        request();
    } else if (h.action == 304) {
        auto next = shiftDay(day_, weekly_ ? 7 : 1), today = localDay(utcNow());
        day_ = std::min(next, today);
        followToday_ = day_ == today;
        scroll_ = 0;
        request();
    } else if (h.action == 305) {
        followToday_ = true;
        day_ = localDay(utcNow());
        request();
    }
    if (window_)
        InvalidateRect(window_, nullptr, FALSE);
}
LRESULT CALLBACK Ui::proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Ui *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        self = static_cast<Ui *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
        self->window_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_NCCALCSIZE:
        if (w) {
            if (IsZoomed(h)) {
                auto params = reinterpret_cast<NCCALCSIZE_PARAMS *>(l);
                MONITORINFO monitor{sizeof(monitor)};
                if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &monitor))
                    params->rgrc[0] = monitor.rcWork;
            }
            return 0;
        }
        break;
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &pt);
        RECT client{};
        GetClientRect(h, &client);
        float scale = GetDpiForWindow(h) / 96.0f;
        float x = pt.x / scale, y = pt.y / scale, width = client.right / scale,
              height = client.bottom / scale;
        if (!IsZoomed(h)) {
            bool left = x<6, right = x> width - 6, top = y<6, bottom = y> height - 6;
            if (top && left)
                return HTTOPLEFT;
            if (top && right)
                return HTTOPRIGHT;
            if (bottom && left)
                return HTBOTTOMLEFT;
            if (bottom && right)
                return HTBOTTOMRIGHT;
            if (left)
                return HTLEFT;
            if (right)
                return HTRIGHT;
            if (top)
                return HTTOP;
            if (bottom)
                return HTBOTTOM;
        }
        auto index = self->hitAt(x, y);
        if (index >= 0)
            return self->hits_[index].action == 901 ? HTMAXBUTTON : HTCLIENT;
        if (y < ui::metrics::toolbar)
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCLBUTTONDOWN:
        if (w == HTMAXBUTTON)
            return 0;
        break;
    case WM_NCLBUTTONUP:
        if (w == HTMAXBUTTON) {
            self->act({{}, 901, {}});
            return 0;
        }
        break;
    case WM_NCMOUSEMOVE:
        if (w == HTMAXBUTTON) {
            POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &pt);
            float scale = GetDpiForWindow(h) / 96.0f;
            auto next = self->hitAt(pt.x / scale, pt.y / scale);
            if (self->hover_ != next) {
                self->hover_ = next;
                InvalidateRect(h, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE | TME_NONCLIENT, h, 0};
            TrackMouseEvent(&tracking);
        }
        break;
    case WM_NCMOUSELEAVE:
        self->hover_ = -1;
        InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE && self->page_ == settingsPage) {
            self->autoStart_ = autoStartEnabled();
            InvalidateRect(h, nullptr, FALSE);
        }
        break;
    case WM_PAINT:
        self->paint();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        if (w == SIZE_MINIMIZED)
            return 0;
        if (self->target_ && FAILED(self->target_->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l))))) {
            self->paintCache_.resetTarget();
            self->target_.Reset();
        }
        self->refreshVisibleIcons();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        auto r = reinterpret_cast<RECT *>(l);
        self->paintCache_.resetTarget();
        self->target_.Reset();
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto p = reinterpret_cast<MINMAXINFO *>(l);
        UINT dpi = GetDpiForWindow(h);
        p->ptMinTrackSize = {MulDiv(920, dpi, 96), MulDiv(680, dpi, 96)};
        return 0;
    }
    case WM_LBUTTONUP: {
        float scale = GetDpiForWindow(h) / 96.0f, x = GET_X_LPARAM(l) / scale,
              y = GET_Y_LPARAM(l) / scale;
        if (auto index = self->hitAt(x, y); index >= 0)
            self->act(self->hits_[index]);
        return 0;
    }
    case WM_MOUSEMOVE: {
        float scale = GetDpiForWindow(h) / 96.0f;
        float x = GET_X_LPARAM(l) / scale, y = GET_Y_LPARAM(l) / scale;
        int next = self->hitAt(x, y);
        if (next != self->hover_) {
            self->hover_ = next;
            InvalidateRect(h, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, h, 0};
        TrackMouseEvent(&tracking);
        return 0;
    }
    case WM_MOUSELEAVE:
        self->hover_ = -1;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && self->hover_ >= 0 &&
            self->hover_ < static_cast<int>(self->hits_.size())) {
            SetCursor(LoadCursorW(nullptr,
                                  self->hits_[self->hover_].action >= 900 ? IDC_ARROW : IDC_HAND));
            return TRUE;
        }
        break;
    case WM_MOUSEWHEEL: {
        const int direction = GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1;
        if (self->page_ == detailPage || self->page_ == remindersPage || self->page_ == settingsPage) {
            self->scrollBody(direction * size::row);
            return 0;
        }
        RECT client{};
        GetClientRect(h, &client);
        self->scrollRanking(direction, client.bottom * 96.0f / GetDpiForWindow(h));
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_HOME || w == VK_END || w == VK_PRIOR || w == VK_NEXT) {
            if (self->page_ == detailPage || self->page_ == remindersPage || self->page_ == settingsPage) {
                const auto page = static_cast<int>(std::max<float>(
                    size::row, self->bodyViewport_.bottom - self->bodyViewport_.top - size::row));
                const int delta = w == VK_HOME ? -self->bodyScrollMax_
                    : w == VK_END ? self->bodyScrollMax_ : w == VK_PRIOR ? -page : page;
                self->scrollBody(delta);
                return 0;
            }
            RECT client{};
            GetClientRect(h, &client);
            const auto height = client.bottom * 96.0f / GetDpiForWindow(h);
            const auto page = self->listCapacity(height);
            const int delta = w == VK_HOME ? -self->scroll_ : w == VK_END ? self->rankingCount()
                : w == VK_PRIOR ? -page : page;
            self->scrollRanking(delta, height);
            return 0;
        }
        if (GetKeyState(VK_CONTROL) < 0 && w >= '1' && w <= '4') {
            self->act({{}, firstNavigation + static_cast<int>(w - '1'), {}});
            return 0;
        }
        if ((w == VK_LEFT || w == VK_RIGHT) && self->focus_ >= 0 &&
            self->focus_ < static_cast<int>(self->hits_.size())) {
            auto action = self->hits_[self->focus_].action;
            const bool tab = action >= firstNavigation && action < firstNavigation + navigationCount;
            if (tab || (action >= 301 && action <= 302)) {
                int first = tab ? firstNavigation : 301, count = tab ? navigationCount : 2;
                const int next = first + (action - first + (w == VK_RIGHT ? 1 : count - 1)) % count;
                const auto role = self->hits_[self->focus_].role;
                self->act({{}, next, {}});
                // Retain segment focus so successive arrows continue to switch options.
                for (size_t i = 0; i < self->hits_.size(); ++i)
                    if (self->hits_[i].action == next && self->hits_[i].role == role)
                        self->focus_ = static_cast<int>(i);
                return 0;
            }
        }
        if (w == VK_TAB && !self->hits_.empty()) {
            int count = static_cast<int>(self->hits_.size());
            bool reverse = GetKeyState(VK_SHIFT) < 0;
            if (self->focus_ < 0 && reverse)
                self->focus_ = 0;
            for (int i = 0; i < count; i++) {
                self->focus_ = (self->focus_ + (reverse ? count - 1 : 1)) % count;
                if (self->hits_[self->focus_].action)
                    break;
            }
            const auto &hit = self->hits_[self->focus_];
            if (hit.contentBottom > 0) {
                if (hit.contentTop - self->bodyScroll_ < self->bodyViewport_.top)
                    self->bodyScroll_ = static_cast<int>(std::floor(hit.contentTop - self->bodyViewport_.top));
                else if (hit.contentBottom - self->bodyScroll_ > self->bodyViewport_.bottom)
                    self->bodyScroll_ = static_cast<int>(std::ceil(hit.contentBottom - self->bodyViewport_.bottom));
                self->bodyScroll_ = std::clamp(self->bodyScroll_, 0, self->bodyScrollMax_);
                self->refreshVisibleIcons();
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        if ((w == VK_RETURN || w == VK_SPACE) && self->focus_ >= 0 &&
            self->focus_ < static_cast<int>(self->hits_.size())) {
            self->act(self->hits_[self->focus_]);
            return 0;
        }
        if (w == VK_ESCAPE && self->page_ == detailPage) {
            self->act({{}, 100, {}});
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        self->window_ = nullptr;
        self->pendingMerge_.clear();
        self->pendingMembers_.clear();
        self->pendingReminderChoices_ = false;
        self->reminderSection_ = ReminderSection::None;
        self->paintCache_ = {};
        self->snapshot_ = {};
        self->reminderRows_ = std::vector<ReminderRow>{};
        self->requestedIconApps_.clear();
        self->requestedIconCount_ = 0;
        ++self->request_;
        if (self->service_)
            self->service_->send({Command::ReleaseView});
        self->target_.Reset();
        self->factory_.Reset();
        self->textFactory_.Reset();
        self->hits_.clear();
        self->hover_ = self->focus_ = -1;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
bool Ui::renderPng(const std::filesystem::path &path, Snapshot snapshot, int page,
                   std::string selected, int width, int height, int contentScroll) {
    page_ = page;
    bodyScroll_ = std::max(0, contentScroll);
    selected_ = std::move(selected);
    snapshot.page = static_cast<ViewPage>(page);
    snapshot.ready = true;
    setSnapshot(std::move(snapshot));
    if (page_ == settingsPage)
        autoStart_ = autoStartEnabled();
    if (page_ == detailPage && !snapshot_.selected.app.id.empty())
        selected_ = snapshot_.selected.app.id;
    day_ = snapshot_.day;
    weekly_ = snapshot_.weekly;
    factories();
    if (!factory_ || !textFactory_)
        return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))))
        return false;
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                                 &bitmap)))
        return false;
    ComPtr<ID2D1RenderTarget> rt;
    auto props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (FAILED(factory_->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt)))
        return false;
    paintCache_.resetTarget();
    rt->BeginDraw();
    auto drawn = draw(rt.Get(), static_cast<float>(width), static_cast<float>(height));
    auto ended = rt->EndDraw();
    paintCache_.resetTarget();
    if (FAILED(drawn) || FAILED(ended))
        return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)))
        return false;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
        return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(width, height)))
        return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frame->SetPixelFormat(&format)) ||
        FAILED(frame->WriteSource(bitmap.Get(), nullptr)) || FAILED(frame->Commit()))
        return false;
    return SUCCEEDED(encoder->Commit());
}
} // namespace tt
