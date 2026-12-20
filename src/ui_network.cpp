#include "ui.h"
#include <algorithm>

namespace tt {
namespace {
namespace theme = ui::theme;
namespace size = ui::metrics;
} // namespace

void Ui::drawNetwork(ui::Canvas &c, float x, float right, float height) {
    drawPeriod(c, x, right);
    const auto &network = snapshot_.network;
    const bool current = snapshot_.ready && snapshot_.page == ViewPage::Network && snapshot_.day == day_ &&
                         snapshot_.weekly == weekly_;
    const auto &status = network.status;
    drawTotal(c, x, right, size::networkSummary(height),
              L"总流量", current ? formatNetworkBytes(network.bytes.total()) : L"—");

    const auto top = rankingTop(height);
    const auto counts = top - 53;
    if (current)
        c.text(L"下载 " + formatNetworkBytes(network.bytes.received) + L"    上传 " +
                   formatNetworkBytes(network.bytes.sent),
               {x + 225, counts, right - 225, counts + size::control}, size::body, theme::secondary,
               400, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (snapshot_.ready && status.phase != NetworkPhase::Recording) {
        c.text(ui::networkStatusText(status), {x, counts, x + 220, counts + size::control},
               size::body, theme::secondary);
        if (status.phase == NetworkPhase::Off || status.phase == NetworkPhase::Authorization ||
            status.phase == NetworkPhase::Unavailable)
            linkButton(c, ui::controlRect(right, counts), L"前往设置", 223, {}, false, true);
    }
    const int capacity = listCapacity(height), count = rankingCount();
    scroll_ = std::clamp(scroll_, 0, std::max(0, count - capacity));
    const int visible = std::min(count - scroll_, capacity);
    rankingHeader(c, x, right, top, count, visible,
                  current ? L"暂无流量记录" : L"正在读取…");
    for (int i = 0; i < visible; ++i) {
        const auto &row = network.apps[scroll_ + i];
        const float y = top + size::rankingGap + i * size::row;
        rankingRow(c, x, right, y, row.app, row.icon, formatNetworkBytes(row.bytes.total()), false);
        c.text(L"↓ " + formatNetworkBytes(row.bytes.received) + L"    ↑ " +
                   formatNetworkBytes(row.bytes.sent),
               {x + (right - x) * .36f, y, right - 164, y + size::row}, size::body, theme::secondary,
               400, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (i + 1 < visible)
            c.line(x + 52, y + size::row, right, y + size::row, theme::separator);
    }
}
} // namespace tt
