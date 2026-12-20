#include "network_windows.h"
#include "network_wire.h"
#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <taskschd.h>
#include <wrl/client.h>

namespace tt::network {
namespace {
using Microsoft::WRL::ComPtr;
struct TaskString {
    BSTR value;
    explicit TaskString(const wchar_t *text) : value(SysAllocString(text)) {}
    explicit TaskString(const std::wstring &text) : TaskString(text.c_str()) {}
    ~TaskString() { SysFreeString(value); }
    TaskString(const TaskString &) = delete;
    operator BSTR() const { return value; }
    VARIANT variant() const {
        VARIANT out{};
        out.vt = VT_BSTR;
        out.bstrVal = value;
        return out;
    }
};

struct SecurityDescriptor {
    PSECURITY_DESCRIPTOR value{};
    explicit SecurityDescriptor(const std::wstring &sddl) {
        ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &value,
                                                             nullptr);
    }
    ~SecurityDescriptor() { LocalFree(value); }
    SecurityDescriptor(const SecurityDescriptor &) = delete;
};

struct CollectorImage {
    const char *bytes{};
    DWORD size{};
};

CollectorImage embeddedCollector() {
    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(collectorResource), RT_RCDATA);
    const auto data = resource ? LoadResource(module, resource) : nullptr;
    const auto *bytes = data ? static_cast<const char *>(LockResource(data)) : nullptr;
    return {bytes, bytes ? SizeofResource(module, resource) : 0};
}

DWORD winError(HRESULT result) {
    if (SUCCEEDED(result))
        return ERROR_SUCCESS;
    return HRESULT_FACILITY(result) == FACILITY_WIN32 ? HRESULT_CODE(result)
                                                     : static_cast<DWORD>(result);
}

HRESULT openScheduler(ComPtr<ITaskService> &service, ComPtr<ITaskFolder> &folder) {
    HRESULT result = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&service));
    if (SUCCEEDED(result))
        result = service->Connect({}, {}, {}, {});
    if (SUCCEEDED(result))
        result = service->GetFolder(TaskString(L"\\"), &folder);
    return result;
}

bool isMissing(HRESULT error) {
    return error == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
           error == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
}

bool trustedOwner(PSID owner) {
    return IsWellKnownSid(owner, WinBuiltinAdministratorsSid) ||
           IsWellKnownSid(owner, WinLocalSystemSid);
}

DWORD verifyDirectory(const std::filesystem::path &directory) {
    Handle handle(CreateFileW(directory.c_str(), READ_CONTROL|WRITE_DAC, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                             nullptr));
    if (handle.get() == INVALID_HANDLE_VALUE)
        return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle.get(), &info))
        return GetLastError();
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return ERROR_ACCESS_DENIED;
    PSID owner{};
    PSECURITY_DESCRIPTOR current{};
    DWORD result = GetSecurityInfo(handle.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                   &owner, nullptr, nullptr, nullptr, &current);
    if (!result && (!owner || !trustedOwner(owner)))
        result = ERROR_ACCESS_DENIED;
    LocalFree(current);
    if (result)
        return result;

    SecurityDescriptor descriptor(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;BU)");
    BOOL present{}, defaulted{};
    PACL dacl{};
    if (!descriptor.value ||
        !GetSecurityDescriptorDacl(descriptor.value, &present, &dacl, &defaulted))
        return GetLastError();
    return SetSecurityInfo(handle.get(), SE_FILE_OBJECT,
                           DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                           nullptr, nullptr, dacl, nullptr);
}

DWORD deploy(const std::filesystem::path &path) {
    auto directory = path.parent_path();
    SecurityDescriptor security(L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;BU)");
    if (!security.value)
        return GetLastError();
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), security.value, FALSE};
    if (!CreateDirectoryW(directory.c_str(), &attributes) && GetLastError() != ERROR_ALREADY_EXISTS)
        return GetLastError();
    if (const auto status = verifyDirectory(directory))
        return status;

    const auto [bytes, size] = embeddedCollector();
    if (!size)
        return ERROR_RESOURCE_DATA_NOT_FOUND;
    const auto temporary = directory / L"TimeTraceCollector.new";
    // Neither the input executable nor its destination is taken from the task arguments.
    DeleteFileW(temporary.c_str());
    Handle file(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE)
        return GetLastError();
    DWORD written{};
    const bool saved = WriteFile(file.get(), bytes, size, &written, nullptr) && written == size &&
                       FlushFileBuffers(file.get());
    const DWORD writeError = saved ? ERROR_SUCCESS : GetLastError();
    file.reset();
    if (saved && MoveFileExW(temporary.c_str(), path.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return ERROR_SUCCESS;
    DWORD result = saved ? GetLastError() : writeError;
    DeleteFileW(temporary.c_str());
    return result ? result : ERROR_WRITE_FAULT;
}

HRESULT registerTask(ITaskService *service, ITaskFolder *folder, const std::wstring &sid,
                     const std::filesystem::path &path) {
    ComPtr<ITaskDefinition> definition;
    ComPtr<IPrincipal> principal;
    ComPtr<ITaskSettings> settings;
    ComPtr<IActionCollection> actions;
    ComPtr<IAction> action;
    ComPtr<IExecAction> exec;
    const TaskString system(L"S-1-5-18");
    HRESULT result;
    if (FAILED(result = service->NewTask(0, &definition)) ||
        FAILED(result = definition->get_Principal(&principal)) ||
        FAILED(result = principal->put_UserId(system)) ||
        FAILED(result = principal->put_LogonType(TASK_LOGON_SERVICE_ACCOUNT)) ||
        FAILED(result = definition->get_Settings(&settings)) ||
        FAILED(result = settings->put_ExecutionTimeLimit(TaskString(L"PT0S"))) ||
        FAILED(result = settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE)) ||
        FAILED(result = settings->put_StopIfGoingOnBatteries(VARIANT_FALSE)) ||
        FAILED(result = settings->put_StartWhenAvailable(VARIANT_FALSE)) ||
        FAILED(result = settings->put_MultipleInstances(TASK_INSTANCES_PARALLEL)) ||
        FAILED(result = definition->get_Actions(&actions)) ||
        FAILED(result = actions->Create(TASK_ACTION_EXEC, &action)) ||
        FAILED(result = action.As(&exec)) ||
        FAILED(result = exec->put_Path(TaskString(path.native()))) ||
        FAILED(result = exec->put_WorkingDirectory(TaskString(path.parent_path().native()))) ||
        FAILED(result = exec->put_Arguments(TaskString(sid + L" $(Arg0)"))))
        return result;
    // The requesting account can run/read the fixed action. Only administrators and SYSTEM
    // can replace the action, arguments, permissions or the binary it points to.
    const TaskString taskName(std::wstring(taskPrefix) + sid);
    const TaskString sd(L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FRFX;;;" + sid + L")");
    ComPtr<IRegisteredTask> task;
    return folder->RegisterTaskDefinition(taskName, definition.Get(),
                                          TASK_CREATE_OR_UPDATE | TASK_DONT_ADD_PRINCIPAL_ACE,
                                          system.variant(), {}, TASK_LOGON_SERVICE_ACCOUNT,
                                          sd.variant(), &task);
}
} // namespace

bool collectorInstalled(const std::wstring &sid) {
    auto path = collectorPath(sid);
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> folder;
    ComPtr<IRegisteredTask> task;
    return SUCCEEDED(openScheduler(service, folder)) &&
           SUCCEEDED(folder->GetTask(TaskString(std::wstring(taskPrefix) + sid), &task));
}

DWORD requestCollector(const std::wstring &sid, DWORD session) {
    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> folder;
    ComPtr<IRegisteredTask> task;
    ComPtr<IRunningTask> run;
    auto result = openScheduler(service, folder);
    if (SUCCEEDED(result))
        result = folder->GetTask(TaskString(std::wstring(taskPrefix) + sid), &task);
    VARIANT_BOOL enabled{};
    if (SUCCEEDED(result))
        result = task->get_Enabled(&enabled);
    if (SUCCEEDED(result) && enabled != VARIANT_TRUE)
        return ERROR_ACCESS_DENIED;
    if (SUCCEEDED(result)) {
        // Task Scheduler maps this value to its $(Arg0) placeholder.
        const TaskString parameter(std::to_wstring(session));
        result = task->Run(parameter.variant(), &run);
    }
    return winError(result);
}

DWORD provisionCollector(const std::wstring &sid, bool remove) {
    auto path = collectorPath(sid);
    if (path.empty())
        return ERROR_INVALID_PARAMETER;
    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> folder;
    auto result = openScheduler(service, folder);
    if (FAILED(result))
        return winError(result);
    const TaskString taskName(std::wstring(taskPrefix) + sid);
    ComPtr<IRegisteredTask> existing;
    result = folder->GetTask(taskName, &existing);
    if (SUCCEEDED(result)) {
        // Normally TimeTrace has already drained and closed its pipe.
        existing->Stop(0);
    } else if (!isMissing(result))
        return winError(result);
    if (remove) {
        result = folder->DeleteTask(taskName, 0);
        if (FAILED(result) && !isMissing(result))
            return winError(result);
        if (GetFileAttributesW(path.parent_path().c_str()) == INVALID_FILE_ATTRIBUTES)
            return ERROR_SUCCESS;
        if (auto status = verifyDirectory(path.parent_path()))
            return status;
        if (!DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
            return GetLastError();
        DeleteFileW((path.parent_path() / L"TimeTraceCollector.new").c_str());
        if (!RemoveDirectoryW(path.parent_path().c_str()) && GetLastError() != ERROR_DIR_NOT_EMPTY)
            return GetLastError();
        return ERROR_SUCCESS;
    }
    if (auto status = deploy(path))
        return status;
    result = registerTask(service.Get(), folder.Get(), sid, path);
    // If Task Scheduler reports a registration warning or partial failure,
    // preserve the protected binary so retry and uninstall can reconcile it.
    return winError(result);
}

Handle authorizeCollector(HWND window, bool remove, DWORD &error) {
    wchar_t exe[32768]{};
    auto length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    auto sid = currentUserSid();
    if (sid.empty() || length == 0 || length >= std::size(exe)) {
        error = ERROR_INVALID_PARAMETER;
        return {};
    }
    std::wstring args = remove ? L"--network-remove " : L"--network-setup ";
    args += sid;
    SHELLEXECUTEINFOW exec{sizeof(exec)};
    exec.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    exec.hwnd = window;
    exec.lpVerb = L"runas";
    exec.lpFile = exe;
    exec.lpParameters = args.c_str();
    exec.nShow = SW_HIDE;
    if (!ShellExecuteExW(&exec)) {
        error = GetLastError();
        return {};
    }
    error = ERROR_SUCCESS;
    return Handle(exec.hProcess);
}
} // namespace tt::network
