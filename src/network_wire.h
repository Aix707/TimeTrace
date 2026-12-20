#pragma once

#include "network_data.h"
#include <algorithm>
#include <cstring>
#include <string_view>
#include <windows.h>

namespace tt::network {
constexpr uint32_t wireVersion = 0x544e0001;
constexpr wchar_t taskPrefix[] = L"TimeTrace Network ";
constexpr wchar_t executableName[] = L"TimeTraceCollector.exe";
constexpr int collectorResource = 178;

enum class FrameKind : uint32_t { Ready, Usage, Incomplete, Finished, Error };
struct Frame {
    uint32_t version{wireVersion};
    FrameKind kind{};
    uint32_t day{}, error{};
    NetworkBytes bytes;
    wchar_t path[1024]{}, appId[512]{};
};
static_assert(sizeof(Frame) == 3104);
constexpr char finishCommand = 'F';

inline bool validDay(uint32_t day) {
    unsigned year = day / 10000, month = day / 100 % 100, date = day % 100;
    constexpr unsigned monthDays[]{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (year < 1601 || year > 9999 || month < 1 || month > 12 || date < 1)
        return false;
    const bool leap = month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return date <= monthDays[month - 1] + leap;
}
inline std::string dayString(uint32_t day) {
    auto digits = std::to_string(day);
    return digits.substr(0, 4) + '-' + digits.substr(4, 2) + '-' + digits.substr(6, 2);
}
inline bool validFrame(const Frame &frame) {
    if (frame.version != wireVersion)
        return false;
    switch (frame.kind) {
    case FrameKind::Ready:
    case FrameKind::Finished:
        return frame.day == 0 && frame.error == 0;
    case FrameKind::Error:
        return frame.day == 0 && frame.error != 0;
    case FrameKind::Incomplete:
        return validDay(frame.day);
    case FrameKind::Usage:
        return validDay(frame.day) && frame.bytes.sent >= 0 && frame.bytes.received >= 0 &&
               frame.bytes.total() > 0 && std::ranges::find(frame.path, L'\0') != std::end(frame.path) &&
               std::ranges::find(frame.appId, L'\0') != std::end(frame.appId);
    }
    return false;
}

struct Packet {
    DWORD pid{}, size{};
    bool sent{};
};
constexpr uint16_t packetIds[]{10, 11, 26, 27, 42, 43, 58, 59};
constexpr size_t addressBytes(uint16_t id) {
    return id == 26 || id == 27 || id == 58 || id == 59 ? 16 : 4;
}
inline bool decodePacket(uint16_t id, uint8_t version, const void *data, size_t length,
                         Packet &packet) {
    const bool sent = id == 10 || id == 26 || id == 42 || id == 58;
    const bool received = id == 11 || id == 27 || id == 43 || id == 59;
    if ((!sent && !received) || version != 0 || !data)
        return false;

    const auto addressLength = addressBytes(id);
    if (length < 8 + 2 * addressLength)
        return false;
    const auto *bytes = static_cast<const unsigned char *>(data);
    const auto loopback = [addressLength](const unsigned char *address) {
        if (addressLength == 4)
            return address[0] == 127;
        constexpr unsigned char loop[16]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        return std::memcmp(address, loop, 16) == 0 ||
               (std::memcmp(address, loop, 10) == 0 && address[10] == 255 && address[11] == 255 &&
                address[12] == 127);
    };
    if (loopback(bytes + 8) || loopback(bytes + 8 + addressLength))
        return false;
    std::memcpy(&packet.pid, bytes, sizeof(packet.pid));
    std::memcpy(&packet.size, bytes + 4, sizeof(packet.size));
    packet.sent = sent;
    return packet.pid > 4 && packet.size != 0;
}

inline std::wstring pipeName(std::wstring_view sid, DWORD session) {
    return L"\\\\.\\pipe\\TimeTrace.Network." + std::wstring(sid) + L"." + std::to_wstring(session);
}
} // namespace tt::network
