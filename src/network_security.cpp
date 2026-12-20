#include "network_windows.h"
#include "network_wire.h"
#include <sddl.h>
#include <shlobj.h>

namespace tt::network {
std::wstring tokenUserSid(HANDLE token, DWORD *session) {
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD size{};
    if (!GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size) ||
        (session && !GetTokenInformation(token, TokenSessionId, session, sizeof(*session), &size)))
        return {};
    LPWSTR sid{};
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buffer)->User.Sid, &sid))
        return {};
    std::wstring result(sid);
    LocalFree(sid);
    return result;
}

std::wstring currentUserSid() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    return tokenUserSid(Handle(token).get());
}

bool isElevated() {
    HANDLE raw{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw))
        return false;
    Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD size{};
    return GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &size) &&
           elevation.TokenIsElevated;
}

Handle createCollectorPipe(const std::wstring &name, DWORD &error) {
    PSECURITY_DESCRIPTOR descriptor{};
    // The creator needs access to open the first server handle. Reduce its ACL
    // before listening so only SYSTEM can open a client handle.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
        error = GetLastError();
        return {};
    }
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
    Handle pipe(CreateNamedPipeW(name.c_str(),
                                 PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE |
                                     FILE_FLAG_OVERLAPPED | WRITE_DAC,
                                 PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,
                                 1, 4096, 128 * 1024, 0, &security));
    error = pipe.get() == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    LocalFree(descriptor);
    if (error)
        return {};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;RC;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
        error = GetLastError();
        return {};
    }
    error = SetKernelObjectSecurity(pipe.get(), DACL_SECURITY_INFORMATION, descriptor)
                ? ERROR_SUCCESS
                : GetLastError();
    LocalFree(descriptor);
    return error ? Handle{} : std::move(pipe);
}

std::filesystem::path collectorPath(const std::wstring &sid) {
    if (!sid.starts_with(L"S-1-") || sid.size() > 184 ||
        sid.find_first_not_of(L"0123456789-", 4) != std::wstring::npos)
        return {};
    PSID parsed{};
    if (!ConvertStringSidToSidW(sid.c_str(), &parsed))
        return {};
    LocalFree(parsed);
    PWSTR programFiles{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, KF_FLAG_DEFAULT, nullptr,
                                    &programFiles)))
        return {};
    auto path = std::filesystem::path(programFiles) / (std::wstring(taskPrefix) + sid) /
                executableName;
    CoTaskMemFree(programFiles);
    return path;
}
} // namespace tt::network
