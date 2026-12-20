#include "network_monitor.h"
#include "core.h"
#include "network_wire.h"

namespace tt {
using namespace network;
namespace {
constexpr DWORD startupMs = 7000, shutdownMs = 3000;
constexpr size_t pendingLimit = 8192;

bool authorizationError(DWORD error) {
    return error == ERROR_ACCESS_DENIED || error == ERROR_FILE_NOT_FOUND ||
           error == ERROR_PATH_NOT_FOUND || error == ERROR_ELEVATION_REQUIRED ||
           error == ERROR_CANCELLED || error == ERROR_REVISION_MISMATCH;
}

bool expectedPeer(HANDLE pipe) {
    ULONG client{}, session{};
    if (!GetNamedPipeClientProcessId(pipe, &client) ||
        !GetNamedPipeClientSessionId(pipe, &session) || session != 0)
        return false;
    // A normal token cannot open a SYSTEM process token. The pipe DACL only permits
    // SYSTEM (and owner rights on the server handle). An inaccessible peer in
    // session zero is expected; a queryable token must also explicitly be SYSTEM.
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client));
    HANDLE token{};
    if (!process || !OpenProcessToken(process.get(), TOKEN_QUERY, &token))
        return true;
    return tokenUserSid(Handle(token).get()) == L"S-1-5-18";
}
} // namespace

struct NetworkMonitor::Pipe {
    enum Step { Connecting, Reading } step{Connecting};
    Handle pipe, event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED io{};
    Frame frame;
    uint64_t started{GetTickCount64()};
    bool pending{}, finishing{};

    ~Pipe() {
        if (pending) {
            CancelIoEx(pipe.get(), &io);
            DWORD unused{};
            GetOverlappedResult(pipe.get(), &io, &unused, TRUE);
        }
    }
    void prepare() {
        ResetEvent(event.get());
        io = {};
        io.hEvent = event.get();
    }
};

NetworkMonitor::NetworkMonitor(bool enabled) {
    status_ = {enabled ? NetworkPhase::Starting : NetworkPhase::Off, enabled, {}};
}
NetworkMonitor::~NetworkMonitor() = default;

void NetworkMonitor::configure(bool enabled, std::shared_ptr<void> authorization, DWORD error) {
    if (!enabled) {
        finish();
        authorization_.reset();
        status_ = {};
        retry_ = false;
        return;
    }
    if (authorization) {
        if (pipe_)
            finish();
        authorization_ = std::move(authorization);
        status_.phase = NetworkPhase::Authorizing;
        status_.message.clear();
        return;
    }
    if (error) {
        if (pipe_)
            finish();
        fail(error);
        return;
    }
    if (pipe_)
        return;
    status_ = {NetworkPhase::Starting, true, {}};
    retry_ = true;
}

void NetworkMonitor::fail(DWORD error) {
    if (status_.phase == NetworkPhase::Recording)
        incomplete_.insert(localDay(utcNow()));
    status_.phase = authorizationError(error) ? NetworkPhase::Authorization
                                              : NetworkPhase::Unavailable;
    if (error == ERROR_CANCELLED)
        status_.message = L"已取消 Windows 授权";
    else if (error == ERROR_REVISION_MISMATCH)
        status_.message = L"网络采集组件需要更新";
    else if (authorizationError(error))
        status_.message = L"需要 Windows 授权";
    else if (error == ERROR_BUSY)
        status_.message = L"网络采集组件正在退出，请重试";
    else
        status_.message = L"网络采集暂不可用";
    if (status_.phase == NetworkPhase::Unavailable && error != ERROR_BUSY)
        status_.message += L"（" + std::to_wstring(error) + L"）";
    retry_ = false;
    pipe_.reset();
}

void NetworkMonitor::start() {
    retry_ = false;
    if (sid_.empty()) {
        sid_ = currentUserSid();
        if (sid_.empty() || !ProcessIdToSessionId(GetCurrentProcessId(), &session_) || !session_) {
            fail(ERROR_ACCESS_DENIED);
            return;
        }
    }
    auto pipe = std::make_unique<Pipe>();
    if (!pipe->event) {
        fail(ERROR_NOT_ENOUGH_MEMORY);
        return;
    }
    DWORD result{};
    pipe->pipe = createCollectorPipe(pipeName(sid_, session_), result);
    if (!pipe->pipe) {
        fail(result == ERROR_ACCESS_DENIED ? ERROR_BUSY : result);
        return;
    }
    pipe->prepare();
    if (!ConnectNamedPipe(pipe->pipe.get(), &pipe->io)) {
        result = GetLastError();
        if (result == ERROR_IO_PENDING)
            pipe->pending = true;
        else if (result != ERROR_PIPE_CONNECTED) {
            fail(result);
            return;
        }
    }
    pipe_ = std::move(pipe);
    if (auto status = requestCollector(sid_, session_)) {
        fail(status);
        return;
    }
    status_ = {NetworkPhase::Starting, true, {}};
}

bool NetworkMonitor::read() {
    // Process a bounded number of messages per heartbeat so the foreground queue stays responsive.
    for (size_t i = 0; pipe_ && i < 1024; ++i) {
        auto &pipe = *pipe_;
        DWORD count{};
        if (pipe.pending) {
            if (!GetOverlappedResult(pipe.pipe.get(), &pipe.io, &count, FALSE)) {
                const auto error = GetLastError();
                if (error == ERROR_IO_INCOMPLETE)
                    return true;
                pipe.pending = false;
                fail(error);
                return false;
            }
            pipe.pending = false;
        } else if (pipe.step == Pipe::Reading) {
            pipe.prepare();
            if (!ReadFile(pipe.pipe.get(), &pipe.frame, sizeof(Frame), &count, &pipe.io)) {
                const auto error = GetLastError();
                if (error == ERROR_IO_PENDING) {
                    pipe.pending = true;
                    return true;
                }
                fail(error);
                return false;
            }
        }
        if (pipe.step == Pipe::Connecting) {
            if (!expectedPeer(pipe.pipe.get())) {
                fail(ERROR_ACCESS_DENIED);
                return false;
            }
            pipe.step = Pipe::Reading;
            continue;
        }
        const auto &frame = pipe.frame;
        if (count != sizeof(Frame) || !validFrame(frame)) {
            fail(ERROR_REVISION_MISMATCH);
            return false;
        }
        if (frame.kind == FrameKind::Error) {
            fail(frame.error);
            return false;
        }
        if (frame.kind == FrameKind::Ready && status_.phase == NetworkPhase::Starting) {
            status_.phase = NetworkPhase::Recording;
        } else if (frame.kind == FrameKind::Finished && pipe.finishing) {
            pipe_.reset();
            return false;
        } else if (status_.phase != NetworkPhase::Recording) {
            fail(ERROR_INVALID_DATA);
            return false;
        } else if (frame.kind == FrameKind::Incomplete) {
            incomplete_.insert(dayString(frame.day));
        } else if (frame.kind == FrameKind::Usage) {
            auto day = dayString(frame.day);
            auto key = std::make_tuple(day, std::wstring(frame.path), std::wstring(frame.appId));
            if (samples_.size() < pendingLimit || samples_.contains(key)) {
                samples_[std::move(key)] += frame.bytes;
            } else {
                incomplete_.insert(std::move(day));
            }
        } else {
            fail(ERROR_INVALID_DATA);
            return false;
        }
    }
    return pipe_ != nullptr;
}

void NetworkMonitor::poll(bool sleeping) {
    if (authorization_) {
        if (WaitForSingleObject(authorization_.get(), 0) == WAIT_TIMEOUT)
            return;
        DWORD result{};
        if (!GetExitCodeProcess(authorization_.get(), &result))
            result = GetLastError();
        authorization_.reset();
        if (result != ERROR_SUCCESS) {
            fail(result);
            return;
        }
        status_ = {NetworkPhase::Starting, true, {}};
        retry_ = true;
    }
    if (!status_.enabled)
        return;
    if (sleeping) {
        if (pipe_)
            finish();
        if (status_.phase != NetworkPhase::Authorization && status_.phase != NetworkPhase::Unavailable)
            status_ = {NetworkPhase::Suspended, true, {}};
        return;
    }
    if (status_.phase == NetworkPhase::Suspended)
        retry_ = true;
    if (!pipe_ && retry_)
        start();
    if (pipe_) {
        read();
        if (pipe_ && status_.phase == NetworkPhase::Starting &&
            GetTickCount64() - pipe_->started >= startupMs)
            fail(ERROR_TIMEOUT);
    }
}

void NetworkMonitor::finish() {
    if (!pipe_)
        return;
    pipe_->finishing = true;
    if (!read())
        return;
    if (status_.phase != NetworkPhase::Recording) {
        pipe_.reset();
        retry_ = true;
        return;
    }
    auto &pipe = *pipe_;
    Handle written(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    OVERLAPPED io{};
    io.hEvent = written.get();
    DWORD count{};
    bool sent = written && WriteFile(pipe.pipe.get(), &finishCommand, 1, &count, &io);
    if (written && !sent && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(io.hEvent, 250) != WAIT_OBJECT_0)
            CancelIoEx(pipe.pipe.get(), &io);
        sent = GetOverlappedResult(pipe.pipe.get(), &io, &count, TRUE) && count == 1;
    }
    const auto until = GetTickCount64() + shutdownMs;
    while (sent && pipe_ && GetTickCount64() < until) {
        if (!read())
            break;
        if (pipe_->pending)
            WaitForSingleObject(pipe_->event.get(), 20);
    }
    if (pipe_)
        fail(ERROR_TIMEOUT);
    retry_ = status_.phase == NetworkPhase::Recording;
}

void NetworkMonitor::clearPending() {
    samples_.clear();
    incomplete_.clear();
}
} // namespace tt
