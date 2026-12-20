#include "platform.h"
#include "ui_canvas.h"
#include <functional>
#include <wrl/client.h>
#include "ui.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <type_traits>

namespace tt {
void Service::send(Command) {}
int autoStartReads{};
bool autoStartEnabled() {
    ++autoStartReads;
    return false;
}
bool setAutoStart(bool) {
    return true;
}
} // namespace tt

namespace {
using Microsoft::WRL::ComPtr;
int checks{};
void require(bool condition, const char *description) {
    if (!condition)
        throw std::runtime_error(description);
    ++checks;
}
struct Graphics {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> fonts;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> target;
    explicit Graphics(UINT dpi = 96) {
        require(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                           factory.GetAddressOf())) &&
                    SUCCEEDED(DWriteCreateFactory(
                        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown **>(fonts.GetAddressOf()))),
                "Create native drawing factories");
        require(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                           CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                    SUCCEEDED(wic->CreateBitmap(MulDiv(1140, dpi, 96), MulDiv(810, dpi, 96),
                                                GUID_WICPixelFormat32bppPBGRA,
                                                WICBitmapCacheOnLoad, &bitmap)),
                "Create isolated drawing surface");
        auto properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            static_cast<float>(dpi), static_cast<float>(dpi));
        require(SUCCEEDED(factory->CreateWicBitmapRenderTarget(bitmap.Get(), properties,
                                                               &target)),
                "Create software drawing target");
    }
};
tt::Snapshot fixture() {
    tt::Snapshot result;
    result.day = tt::localDay(tt::utcNow());
    result.total = 15000;
    result.selectedTotal = 10000;
    result.buckets.resize(24);
    result.apps = {{{"a", L"应用 A", L"a.exe"}, 10000},
                   {{"b", L"应用 B", L"b.exe"}, 5000}};
    result.selected = result.apps.front();
    result.members = {result.selected};
    for (const auto &row : result.apps)
        result.catalog.push_back(row.app);
    tt::ReminderView reminder;
    reminder.rule.id = 1;
    reminder.rule.app = "a";
    reminder.name = L"应用 A";
    result.reminders.push_back(reminder);
    return result;
}
} // namespace
namespace tt {
struct UiTestAccess {
    static_assert(std::is_same_v<decltype(&Ui::act), void (Ui::*)(Ui::Hit)>,
                  "Actions must own their input across nested dialog message loops");
    static void draw(Graphics &graphics, Ui &ui, float height = 810, float width = 1140);
    static int hit(const Ui &ui, int action, const std::string &app = {},
                   Ui::Hit::Role role = Ui::Hit::Control);
    static void focusAndIcons(Graphics &graphics);
    static void networkPages(Graphics &graphics);
    static void reminderLayout(Graphics &graphics);
    static HWND createWindow(Ui &ui);
    static void failuresAndLifetime(Graphics &graphics);
};
void UiTestAccess::draw(Graphics &graphics, Ui &ui, float height, float width) {
    ui.textFactory_ = graphics.fonts;
    graphics.target->BeginDraw();
    auto drawn = ui.draw(graphics.target.Get(), width, height);
    auto ended = graphics.target->EndDraw();
    require(SUCCEEDED(drawn) && SUCCEEDED(ended), "Draw native view");
}
int UiTestAccess::hit(const Ui &ui, int action, const std::string &app, Ui::Hit::Role role) {
    auto found = std::find_if(ui.hits_.begin(), ui.hits_.end(), [&](const auto &entry) {
        return entry.action == action && entry.app == app && entry.role == role;
    });
    require(found != ui.hits_.end(), "Expected control exists");
    return static_cast<int>(found - ui.hits_.begin());
}
void UiTestAccess::focusAndIcons(Graphics &graphics) {
    require(tt::applicationNameKey(L"ÄÖÜ Приложение").find(
                tt::applicationNameKey(L"äöü приложение")) != std::string::npos,
            "Search normalization handles non-ASCII case consistently");
    tt::Ui ui(nullptr, nullptr, {});
    ui.snapshot_ = fixture();
    ui.day_ = ui.snapshot_.day;
    ui.page_ = 3;
    ui.selected_ = "a";
    draw(graphics, ui);
    ui.focus_ = hit(ui, 217, "a");
    ui.snapshot_.reminders.front().state.token = "notification";
    draw(graphics, ui);
    require(ui.focus_ == hit(ui, 217, "a"),
            "Reminder actions preserve focus on source management");
    draw(graphics, ui, 680);
    require(ui.focus_ == hit(ui, 217, "a"),
            "Clipped source controls retain identity without invalid focus geometry");
    ui.focus_ = hit(ui, 100);
    ui.snapshot_.reminders.front().state.token.clear();
    draw(graphics, ui);
    require(ui.focus_ == hit(ui, 100) &&
                !ui.hits_[ui.focus_].sameControl(
                    ui.hits_[hit(ui, 100, {}, tt::Ui::Hit::Navigation)]),
            "Back and top overview navigation have separate identities");
    ui.promptMembers("a");
    require(ui.pendingMembers_ == "a", "Source manager requests member icons only on demand");

    ui.page_ = 0;
    ui.focus_ = -1;
    draw(graphics, ui);
    ui.focus_ = hit(ui, 211, "b");
    std::swap(ui.snapshot_.apps[0], ui.snapshot_.apps[1]);
    ui.hover_ = ui.focus_;
    draw(graphics, ui);
    require(ui.focus_ == hit(ui, 211, "b"), "Rank changes preserve focused application");
    require(ui.hover_ == -1, "Rebuilt controls discard stale pointer indices");
    std::erase_if(ui.snapshot_.apps, [](const auto &row) { return row.app.id == "b"; });
    draw(graphics, ui);
    require(ui.focus_ == -1, "Removing a focused application clears focus");

    ui.page_ = 1;
    ui.snapshot_.apps.clear();
    auto icon = LoadIconW(nullptr, IDI_APPLICATION);
    require(icon != nullptr, "Load system icon for reminder regression");
    ui.snapshot_.reminders.front().icon = std::shared_ptr<void>(icon, [](void *) {});
    ui.snapshot_.page = ViewPage::Reminders;
    ui.snapshot_.ready = true;
    ui.setSnapshot(std::move(ui.snapshot_));
    draw(graphics, ui);
    require(ui.paintCache_.icons.contains(ui.snapshot_.reminders.front().icon),
            "Reminder icons work without selected-period usage rows");
}
void UiTestAccess::reminderLayout(Graphics &graphics) {
    Ui ui(nullptr, nullptr, {});
    const auto window = createWindow(ui);
    ui.act({{}, 102, {}});
    auto snapshot = fixture();
    snapshot.page = ViewPage::Reminders;
    snapshot.ready = true;
    snapshot.reminders.front().used = 300000;
    auto &device = snapshot.reminders.emplace_back();
    device.rule.kind = ReminderKind::Device;
    device.used = 35 * 60000;
    snapshot.network.totalReminder.rule = {{}, 8 * networkGB, true};
    snapshot.network.totalReminder.used = 2700 * networkMB;
    snapshot.network.reminders = {
        {{"a", 2 * networkGB, true}, {"a", L"应用 A"}, 2100 * networkMB, true},
        {{"z", 9223372036854LL * networkMB, true}, {"z", L"应用 A"}, 305 * networkMB},
    };
    auto center = [&](int action, const std::string &app = {}) {
        const auto index = hit(ui, action, app);
        const auto &rect = ui.hits_[index].rect;
        const auto y = (rect.top + rect.bottom) / 2;
        require(ui.hitAt((rect.left + rect.right) / 2, y) == index,
                "Each visible reminder control owns its center point");
        return y;
    };
    for (const auto &[width, height] : {std::pair{1140, 810}, std::pair{920, 680}}) {
        const auto dpi = GetDpiForWindow(window);
        SetWindowPos(window, nullptr, 0, 0, MulDiv(width, dpi, 96), MulDiv(height, dpi, 96),
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        ui.update(snapshot);
        draw(graphics, ui, static_cast<float>(height), static_cast<float>(width));
        const auto rest = center(215);
        require(rest == center(214) && rest == 186 && center(224) == center(225),
                "Both reminder cards align the amount, interval and switch on one line");
        require(center(207, "a") == center(224, "a") && center(207, "a") == 518 &&
                    center(207, "z") == center(224, "z") && center(207, "z") == 598,
                "Both columns align in one row and traffic-only applications can add a time rule");
        const auto firstApp = center(207, "a");
        const auto total = center(224);
        snapshot.reminders.back().used = 72 * 60000;
        snapshot.reminders.back().state.token = "valid";
        ui.update(snapshot);
        draw(graphics, ui, static_cast<float>(height), static_cast<float>(width));
        require(center(209) == center(210) && center(209) < rest &&
                    center(224) == total && center(207, "a") == firstApp,
                "Device actions stay by the title without moving the cards");
        snapshot.reminders.back().state.token.clear();
    }
    const auto *rowStorage = ui.reminderRows_.data();
    for (int i = 0; i < 20; ++i) {
        draw(graphics, ui, 680, 920);
        require(ui.reminderRows_.data() == rowStorage && ui.visibleIconApps().size() == 2,
                "Painting and icon lookup keep using the accepted rows");
    }
    snapshot.request = ui.request_ + 1;
    snapshot.reminders.clear();
    ui.update(snapshot);
    require(ui.reminderRows_.size() == 2, "Outdated response does not replace reminder rows");
    snapshot.request = 0;
    snapshot = fixture();
    snapshot.page = ViewPage::Reminders;
    snapshot.ready = true;
    snapshot.network.reminderReadFailed = true;
    ui.update(snapshot);
    draw(graphics, ui, 680, 920);
    center(207, "a");
    require(std::ranges::none_of(ui.hits_, [](const auto &item) {
                return item.action == 224 || item.action == 225;
            }),
            "A failed network reminder read leaves usage actions and hides traffic actions");
    snapshot.ready = false;
    ui.update(snapshot);
    draw(graphics, ui, 680, 920);
    require(ui.reminderRows_.empty() && std::ranges::none_of(ui.hits_, [](const auto &item) {
                return item.action >= 200 && item.action < 300;
            }),
            "An unready snapshot offers no placeholder actions");
    ui.act({{}, 103, {}});
    snapshot.page = ViewPage::Settings;
    ui.update(snapshot);
    draw(graphics, ui, 680, 920);
    const auto reads = autoStartReads;
    for (int i = 0; i < 20; ++i)
        draw(graphics, ui, 680, 920);
    require(autoStartReads == reads, "Twenty settings redraws perform no registry reads");
    SendMessageW(window, WM_KEYDOWN, VK_END, 0);
    draw(graphics, ui, 680, 920);
    const auto folder = ui.hits_[hit(ui, 205)].rect;
    for (int action : {206, 222}) {
        const auto rect = ui.hits_[hit(ui, action)].rect;
        require(rect.left == folder.left && rect.right == folder.right &&
                    rect.bottom - rect.top == 36 && rect.right - rect.left == 160,
                "All privacy buttons have matching widths, right edges and heights");
        center(action);
    }
}
void UiTestAccess::networkPages(Graphics &graphics) {
    Ui ui(nullptr, nullptr, {});
    auto window = createWindow(ui);
    ui.day_ = "2026-12-18";
    ui.weekly_ = true;
    ui.followToday_ = false;
    ui.snapshot_ = fixture();
    ui.snapshot_.day = ui.day_;
    ui.snapshot_.weekly = true;
    ui.snapshot_.ready = true;
    ui.snapshot_.network.status = {NetworkPhase::Authorization, false, {}};
    for (const auto &[action, page] : std::vector<std::pair<int, ViewPage>>{
             {100, ViewPage::Usage}, {101, ViewPage::Network},
             {102, ViewPage::Reminders}, {103, ViewPage::Settings}}) {
        ui.act({{}, action, {}});
        ui.snapshot_.page = page;
        draw(graphics, ui, 680);
        require(ui.page_ == static_cast<int>(page) && ui.day_ == "2026-12-18" && ui.weekly_,
                "tabs follow display order and preserve the selected period");
        hit(ui, action, {}, Ui::Hit::Navigation);
    }
    hit(ui, 204);
    hit(ui, 220);
    const auto hidden = ui.hits_[hit(ui, 222)].rect;
    require(ui.bodyScrollMax_ > 0 && hidden.bottom < hidden.top,
            "settings clips confirmation actions below the minimum viewport");
    auto before = ui.hits_[hit(ui, 100, {}, Ui::Hit::Navigation)].rect;
    SendMessageW(window, WM_KEYDOWN, VK_END, 0);
    draw(graphics, ui, 680);
    auto clear = ui.hits_[hit(ui, 222)].rect;
    auto after = ui.hits_[hit(ui, 100, {}, Ui::Hit::Navigation)].rect;
    require(clear.bottom > clear.top && before.top == after.top && before.bottom == after.bottom,
            "scrolling settings leaves navigation fixed and exposes traffic removal");
    ui.act({{}, 101, {}});
    ui.snapshot_.page = ViewPage::Network;
    draw(graphics, ui, 680);
    hit(ui, 223);
    require(std::ranges::none_of(ui.hits_, [](const auto &item) { return item.action == 222; }),
            "network page routes setup to settings and contains no clear action");

    ui.act({{}, 102, {}});
    ui.snapshot_.page = ViewPage::Reminders;
    for (char id = 'a'; id <= 'j'; ++id) {
        NetworkReminderRow rule;
        rule.app = {std::string(1, id), L"应用", L"test.exe"};
        rule.rule = {rule.app.id, 2 * networkGB, true};
        ui.snapshot_.network.reminders.push_back(std::move(rule));
    }
    ui.setSnapshot(std::move(ui.snapshot_));
    draw(graphics, ui, 680);
    require(ui.reminderRows_.size() == 10 && std::ranges::any_of(ui.reminderRows_, [&](const auto &entry) {
                const auto row = ui.appReminder(entry);
                return row.id() == "a" && row.usage && row.traffic;
            }),
            "Both rules for one application share the same row");
    ui.focus_ = hit(ui, 207, "j");
    SendMessageW(window, WM_KEYDOWN, VK_TAB, 0);
    draw(graphics, ui, 680);
    const auto &traffic = ui.hits_[hit(ui, 224, "j")];
    require(ui.bodyScroll_ > 0 && traffic.rect.bottom > traffic.rect.top &&
                ui.focus_ == hit(ui, 224, "j"),
            "Tab scrolls the traffic reminder into view");
    ui.reminderSection_ = ReminderSection::Apps;
    ui.bodyScroll_ = 0;
    draw(graphics, ui, 680);
    require(ui.bodyScroll_ > 0 && ui.reminderSection_ == ReminderSection::None,
            "Application traffic notification reveals application reminders");
    ui.focus_ = hit(ui, 102, {}, Ui::Hit::Navigation);
    SendMessageW(window, WM_KEYDOWN, VK_RIGHT, 0);
    draw(graphics, ui, 680);
    require(ui.page_ == static_cast<int>(ViewPage::Settings) &&
                ui.focus_ == hit(ui, 103, {}, Ui::Hit::Navigation),
            "arrow navigation keeps the new tab focused");
    ui.close();
}
HWND UiTestAccess::createWindow(Ui &ui) {
    WNDCLASSW definition{};
    definition.hInstance = GetModuleHandleW(nullptr);
    definition.lpfnWndProc = tt::Ui::proc;
    definition.lpszClassName = L"TimeTrace.UiRegression";
    RegisterClassW(&definition);
    auto window = CreateWindowExW(0, definition.lpszClassName, L"UI regression",
                                  WS_OVERLAPPEDWINDOW, 0, 0, 1140, 810, nullptr, nullptr,
                                  definition.hInstance, &ui);
    require(window != nullptr, "Create hidden UI regression window");
    return window;
}
void UiTestAccess::failuresAndLifetime(Graphics &graphics) {
    tt::ui::PaintCache cache;
    tt::ui::Canvas first(graphics.target.Get(), graphics.fonts.Get(), cache);
    auto brush = first.brush;
    tt::ui::Canvas second(graphics.target.Get(), graphics.fonts.Get(), cache);
    require(SUCCEEDED(first.status) && second.brush.Get() == brush.Get(),
            "Canvases reuse their target brush");
    require(first.font(tt::ui::metrics::body) != nullptr, "Create cached text format");
    auto formats = cache.formats.size();
    cache.resetTarget();
    require(!cache.brush && cache.icons.empty() && cache.formats.size() == formats,
            "Target reset releases target resources and retains fonts");

    tt::ui::Canvas missing(nullptr, nullptr, cache);
    missing.fill({0, 0, 32, 32}, tt::ui::theme::text);
    missing.text(L"unavailable", {0, 0, 200, 40});
    missing.largeNumber(ui::durationLabel(1000), {0, 0, 200, 80});
    require(FAILED(missing.status), "Missing graphics resources safely stop drawing");
    tt::ui::Canvas invalidFont(graphics.target.Get(), graphics.fonts.Get(), cache);
    require(invalidFont.font(-1) == nullptr && FAILED(invalidFont.status),
            "Font creation failure is reported without dereferencing a null resource");
    invalidFont.text(L"still failed", {0, 0, 200, 40});
    require(FAILED(invalidFont.status), "Drawing failure remains sticky within one paint");

    tt::Ui ui(nullptr, nullptr, {});
    tt::Snapshot failure;
    failure.error = L"无法打开数据文件：测试错误";
    ui.update(std::move(failure));
    require(!ui.serviceError_.empty(), "Background startup error survives without a window");
    auto window = createWindow(ui);
    ui.paint();
    require(ui.target_ && ui.paintCache_.brush && !ui.serviceError_.empty(),
            "Opening a window retains the startup error");
    ui.paintCache_.brush = brush;
    InvalidateRect(window, nullptr, FALSE);
    ui.paint();
    require(!ui.target_ && !ui.paintCache_.brush && ui.paintCache_.icons.empty(),
            "EndDraw failure releases target and dependent resources");
    require(!GetUpdateRect(window, nullptr, FALSE),
            "Drawing failure completes painting without scheduling a busy retry");
    InvalidateRect(window, nullptr, FALSE);
    ui.paint();
    require(ui.target_ && ui.paintCache_.brush, "Next ordinary paint recreates resources");
    ui.close();
    require(!ui.window_ && !ui.target_ && !ui.paintCache_.brush && !ui.serviceError_.empty(),
            "Closing releases drawing resources and retains background startup error");
    createWindow(ui);
    ui.paint();
    require(!ui.serviceError_.empty(), "Reopening preserves an unavailable service error");
    tt::Snapshot recovered;
    recovered.request = ui.request_;
    recovered.day = ui.day_;
    // A healthy response supersedes a transient unsolicited error.
    if (!recovered.request)
        recovered.request = ++ui.request_;
    ui.update(std::move(recovered));
    require(ui.serviceError_.empty(), "Successful service response clears a transient error");
    ui.close();
}
} // namespace tt
int main() {
    auto apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try {
        require(SUCCEEDED(apartment), "Initialize graphics apartment");
        {
            Graphics graphics;
            tt::UiTestAccess::focusAndIcons(graphics);
            tt::UiTestAccess::reminderLayout(graphics);
            tt::UiTestAccess::networkPages(graphics);
            tt::UiTestAccess::failuresAndLifetime(graphics);
        }
        {
            Graphics scaled(144);
            tt::UiTestAccess::reminderLayout(scaled);
        }
        CoUninitialize();
        std::cout << "PASS: " << checks << " UI checks\n";
        return 0;
    } catch (const std::exception &error) {
        if (SUCCEEDED(apartment))
            CoUninitialize();
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
