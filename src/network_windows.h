#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <windows.h>

namespace tt::network {
struct CloseHandleDeleter {
    void operator()(void *handle) const {
        if (handle && handle != INVALID_HANDLE_VALUE)
            CloseHandle(handle);
    }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;

std::wstring tokenUserSid(HANDLE token, DWORD *session = nullptr);
std::wstring currentUserSid();
bool isElevated();
Handle createCollectorPipe(const std::wstring &name, DWORD &error);
std::filesystem::path collectorPath(const std::wstring &sid);
DWORD requestCollector(const std::wstring &sid, DWORD session);
DWORD provisionCollector(const std::wstring &sid, bool remove);
bool collectorInstalled(const std::wstring &sid);
Handle authorizeCollector(HWND window, bool remove, DWORD &error);
} // namespace tt::network
