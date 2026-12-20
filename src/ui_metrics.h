#pragma once

namespace tt::ui::metrics {
// Three text sizes, including the duration display. Weight and color supply
// the remaining hierarchy; glyphs use these sizes as well.
constexpr int body = 16, title = 22, display = 44;
constexpr int control = 36, icon = 32, row = 64, preferenceRow = 80;
constexpr int inset = 24, gap = 12, radius = 8, groupRadius = 12;
constexpr int actionWidth = 120, compactWidth = 80, valueWidth = 160, wideWidth = 216;
constexpr int contentWidth = 820, toolbar = 64;
constexpr int periodTop = 94, preferenceTop = 102, sectionHeader = 44, sectionGap = 24;
constexpr int preferenceStep = sectionHeader + preferenceRow + sectionGap;
constexpr int settingsStatistics = preferenceTop + preferenceStep;
constexpr int trafficReminderTop = preferenceTop + preferenceStep;
constexpr int appReminderTop = trafficReminderTop + preferenceStep;
constexpr int firstAppReminderRow = appReminderTop + sectionHeader + control;
constexpr int reminderColumn = 280, toggleColumn = 62;
constexpr int centeredControl = (preferenceRow - control) / 2;
constexpr int rankingGap = 44, rankingBottom = 16;
constexpr int networkRankMin = 318;
constexpr float networkSummary(float height) {
    return height < 900.0f ? height * .20f : 180.0f;
}
constexpr int detailBarBottom = 20;
} // namespace tt::ui::metrics
