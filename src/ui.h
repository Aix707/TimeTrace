#pragma once
#include "platform.h"
#include "notification_protocol.h"
#include "ui_canvas.h"
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <wrl/client.h>

namespace tt {
namespace ui {
struct Canvas;
struct Prompt;
}
class Ui {
  public:
    Ui(Service *service, HWND host, std::filesystem::path directory);
    ~Ui();
    void show(ReminderSection section = ReminderSection::None);
    void update(Snapshot snapshot);
    void request();
    bool visible() const {
        return window_ != nullptr && !IsIconic(window_);
    }
    void close();
    bool renderPng(const std::filesystem::path &path, Snapshot snapshot, int page = 0,
                   std::string selected = {}, int width = 1140, int height = 810,
                   int contentScroll = 0);

  private:
    friend struct UiTestAccess;
    Service *service_;
    HWND host_{}, window_{};
    std::filesystem::path directory_;
    Snapshot snapshot_;
    uint64_t request_{};
    std::vector<std::string> requestedIconApps_;
    size_t requestedIconCount_{};
    int page_{}, scroll_{}, focus_{-1}, hover_{-1};
    int bodyScroll_{}, bodyScrollMax_{};
    D2D1_RECT_F bodyViewport_{};
    bool weekly_{}, followToday_{true}, pendingReminderChoices_{}, bodyDrawing_{}, autoStart_{};
    ReminderSection reminderSection_{ReminderSection::None};
    std::string day_, selected_, pendingMerge_, pendingMembers_;
    std::wstring serviceError_;
    D2D1_POINT_2F pointer_{-1, -1};
    struct Hit {
        enum Role { Control, Navigation };
        D2D1_RECT_F rect;
        int action;
        std::string app;
        float contentTop{}, contentBottom{};
        Role role{Control};
        bool sameControl(const Hit &other) const {
            return role == other.role && action == other.action && app == other.app;
        }
    };
    std::vector<Hit> hits_;
    Microsoft::WRL::ComPtr<ID2D1Factory> factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> textFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> target_;
    ui::PaintCache paintCache_;
    std::shared_ptr<void> appIcon_;
    void factories();
    void button(ui::Canvas &canvas, D2D1_RECT_F rect, const std::wstring &label, int action,
                std::string app = {}, bool primary = false, bool danger = false);
    void linkButton(ui::Canvas &canvas, D2D1_RECT_F rect, const std::wstring &label, int action,
                    std::string app = {}, bool danger = false, bool disclosure = false);
    D2D1_RECT_F linkControl(ui::Canvas &canvas, D2D1_RECT_F rect, int action,
                           std::string app, bool danger, bool disclosure);
    void segments(ui::Canvas &canvas, D2D1_RECT_F rect, const std::vector<std::wstring> &labels,
                  int selected, int firstAction);
    void toggle(ui::Canvas &canvas, D2D1_RECT_F rect, bool enabled, int action);
    void applicationIcon(ui::Canvas &canvas, const std::shared_ptr<void> &icon, D2D1_RECT_F rect);
    void drawSettings(ui::Canvas &canvas, float x, float right, float height);
    void drawNetwork(ui::Canvas &canvas, float x, float right, float height);
    void drawUsage(ui::Canvas &canvas, float x, float right, float height, Millis total);
    void drawOverview(ui::Canvas &canvas, float x, float right, float height);
    void drawDetail(ui::Canvas &canvas, float x, float right, float height);
    void scrollBody(int delta);
    void scrollRanking(int delta, float height);
    void beginBody(ui::Canvas &canvas, D2D1_RECT_F viewport, float contentBottom);
    void endBody(ui::Canvas &canvas, size_t firstHit);
    float preferenceSection(ui::Canvas &canvas, float x, float right, float top,
                            const wchar_t *title, int rows, int header = 0);
    void preferenceToggle(ui::Canvas &canvas, float right, float top, bool enabled, int action);
    void drawPeriod(ui::Canvas &canvas, float x, float right);
    void drawTotal(ui::Canvas &canvas, float x, float right, float top,
                   const std::wstring &label, const std::wstring &value);
    float rankingTop(float height) const;
    int rankingCount() const;
    void rankingHeader(ui::Canvas &canvas, float x, float right, float top, int count,
                       int visible, const wchar_t *empty);
    void rankingRow(ui::Canvas &canvas, float x, float right, float top, const AppInfo &app,
                    const std::shared_ptr<void> &icon, const std::wstring &value, bool open);
    void drawChart(ui::Canvas &canvas, float x, float right, float top, float bottom, Millis total);
    void appReminderRow(ui::Canvas &canvas, const ReminderView &view, float x, float right,
                        float top);
    void reminderActions(ui::Canvas &canvas, float right, float top, const std::string &app = {});
    int hitAt(float x, float y) const;
    bool hovered(D2D1_RECT_F rect) const;
    int listCapacity(float height) const;
    std::vector<std::string> visibleIconApps() const;
    void refreshVisibleIcons();

    void paint();
    HRESULT draw(ID2D1RenderTarget *rt, float width, float height);
    void act(Hit hit);
    void editReminder(const std::string &app, ReminderKind kind);
    void addAppReminder();
    void submitReminder(const ui::Prompt &prompt, std::string app, bool enabled, int64_t rule = 0);
    void promptApp(const std::string &app, bool merge);
    void promptMembers(const std::string &app);
    bool confirmName(const std::string &app, const std::wstring &name, bool &confirmed);
    void drawReminders(ui::Canvas &canvas, float x, float right, float height);
    struct AppReminder {
        const ReminderView *usage{};
        const NetworkReminderRow *traffic{};
        const std::string &id() const { return usage ? usage->rule.app : traffic->app.id; }
        const std::wstring &name() const { return usage ? usage->name : traffic->app.name; }
    };
    struct ReminderRow {
        std::optional<size_t> usage, traffic;
    };
    std::vector<ReminderRow> reminderRows_;
    void setSnapshot(Snapshot snapshot);
    AppReminder appReminder(const ReminderRow &row) const;
    bool remindersReady() const {
        return snapshot_.ready && snapshot_.page == ViewPage::Reminders;
    }
    void reminderValue(ui::Canvas &canvas, float right, float row, int action,
                       std::wstring current, std::wstring setting, const std::string &app = {});
    const ReminderView *reminder(const std::string &app) const;
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
};
} // namespace tt
