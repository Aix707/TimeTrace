#include "network_wire.h"
#include "network_windows.h"
#include <appmodel.h>
#include <evntrace.h>
#include <evntcons.h>
#include <map>
#include <mutex>
#include <set>
#include <shellapi.h>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace tt::network {
namespace {
constexpr GUID networkProvider{0x7dd42a49, 0x5329, 0x4832,
                               {0x8d, 0xfd, 0x43, 0xd9, 0x79, 0x15, 0x3a, 0x88}};
constexpr uint64_t ticksPerMinute = 600000000;
constexpr size_t processLimit = 384, bucketLimit = 512;
constexpr DWORD batchMs = 4000;

uint64_t asTicks(FILETIME value) {
    return (static_cast<uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}
uint64_t clockTicks() {
    FILETIME time{};
    GetSystemTimePreciseAsFileTime(&time);
    return asTicks(time);
}
class LocalDate {
  public:
    uint32_t operator()(uint64_t value) {
        if (minute_ == value / ticksPerMinute)
            return day_;
        const auto now = GetTickCount64();
        if (!checked_ || now - checked_ >= 60000) {
            checked_ = now;
            knownZone_ = GetDynamicTimeZoneInformation(&zone_) != TIME_ZONE_ID_INVALID;
        }
        minute_ = value / ticksPerMinute;
        FILETIME time{static_cast<DWORD>(value), static_cast<DWORD>(value >> 32)};
        SYSTEMTIME utc{}, local{};
        day_ = 0;
        if (FileTimeToSystemTime(&time, &utc) &&
            SystemTimeToTzSpecificLocalTimeEx(knownZone_ ? &zone_ : nullptr, &utc, &local))
            day_ = local.wYear * 10000u + local.wMonth * 100u + local.wDay;
        return day_;
    }

  private:
    DYNAMIC_TIME_ZONE_INFORMATION zone_{};
    uint64_t checked_{}, minute_{UINT64_MAX};
    uint32_t day_{};
    bool knownZone_{};
};

uint32_t currentDay() {
    LocalDate date;
    return date(clockTicks());
}

struct TraceProperties {
    EVENT_TRACE_PROPERTIES value{};
    wchar_t name[240]{};
    explicit TraceProperties(const std::wstring &session) {
        wcscpy_s(name, session.c_str());
        value.Wnode.BufferSize = sizeof(*this);
        value.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        value.Wnode.ClientContext = 2; // FILETIME, including wall-clock adjustments.
        value.LoggerNameOffset = offsetof(TraceProperties, name);
        value.BufferSize = 64;
        value.MinimumBuffers = 4;
        value.MaximumBuffers = 32;
        value.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        value.FlushTimer = 1;
    }
};

struct Peer {
    Handle pipe;
    Handle writeEvent{CreateEventW(nullptr, TRUE, FALSE, nullptr)};

    bool send(const Frame &frame) const {
        if (!writeEvent)
            return false;
        ResetEvent(writeEvent.get());
        OVERLAPPED io{};
        io.hEvent = writeEvent.get();
        DWORD size{};
        if (WriteFile(pipe.get(), &frame, sizeof(frame), &size, &io))
            return size == sizeof(frame);
        if (GetLastError() != ERROR_IO_PENDING)
            return false;
        if (WaitForSingleObject(io.hEvent, 1500) == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe.get(), &io, &size, FALSE) && size == sizeof(frame);
        CancelIoEx(pipe.get(), &io);
        GetOverlappedResult(pipe.get(), &io, &size, TRUE);
        return false;
    }
};

Handle openPeer(const std::wstring &sid, DWORD session) {
    auto name = pipeName(sid, session);
    Handle pipe(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                            nullptr));
    if (pipe.get() == INVALID_HANDLE_VALUE)
        return {};
    ULONG server{}, serverSession{};
    if (!GetNamedPipeServerProcessId(pipe.get(), &server) ||
        !GetNamedPipeServerSessionId(pipe.get(), &serverSession) || serverSession != session)
        return {};
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, server));
    HANDLE token{};
    if (!process || !OpenProcessToken(process.get(), TOKEN_QUERY, &token))
        return {};
    DWORD tokenSession{};
    if (tokenUserSid(Handle(token).get(), &tokenSession) != sid || tokenSession != session)
        return {};
    return pipe;
}

using BucketKey = std::tuple<uint32_t, std::wstring, std::wstring>;
struct Process {
    Handle process;
    uint64_t created{}, seenThrough{}, exited{};
    std::wstring path, appId;
    bool owned{}, uncertain{};
    unsigned generation{};
    uint32_t lastDay{};
    NetworkBytes *lastBucket{};
};

class Collector {
  public:
    Collector(const std::wstring &sid, DWORD session)
        : sid_(sid), session_(session), name_(L"TimeTrace.Network." + sid + L"." + std::to_wstring(session)),
          properties_(name_) {}
    ~Collector() {
        stopTrace();
    }

    DWORD run(const Peer &peer) {
        Handle instance(CreateMutexW(nullptr, FALSE, (L"Global\\" + name_).c_str()));
        DWORD acquired = instance ? WaitForSingleObject(instance.get(), 2000) : WAIT_FAILED;
        if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED)
            return ERROR_BUSY;
        auto status = StartTraceW(&trace_, name_.c_str(), &properties_.value);
        if (status == ERROR_ALREADY_EXISTS) {
            // Only this fixed per-user/session name is reclaimed, under the same mutex.
            TraceProperties stale(name_);
            ControlTraceW(0, name_.c_str(), &stale.value, EVENT_TRACE_CONTROL_STOP);
            status = StartTraceW(&trace_, name_.c_str(), &properties_.value);
        }
        if (status) {
            trace_ = 0;
            return status;
        }

        alignas(EVENT_FILTER_EVENT_ID) unsigned char filter[offsetof(EVENT_FILTER_EVENT_ID, Events) +
                                                           sizeof(packetIds)]{};
        auto *eventIds = reinterpret_cast<EVENT_FILTER_EVENT_ID *>(filter);
        eventIds->FilterIn = TRUE;
        eventIds->Count = static_cast<USHORT>(std::size(packetIds));
        std::memcpy(eventIds->Events, packetIds, sizeof(packetIds));
        EVENT_FILTER_DESCRIPTOR descriptor{reinterpret_cast<ULONGLONG>(eventIds), sizeof(filter),
                                           EVENT_FILTER_TYPE_EVENT_ID};
        ENABLE_TRACE_PARAMETERS enable{};
        enable.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
        enable.EnableFilterDesc = &descriptor;
        enable.FilterDescCount = 1;
        EVENT_TRACE_LOGFILEW log{};
        log.LoggerName = name_.data();
        log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                               PROCESS_TRACE_MODE_RAW_TIMESTAMP;
        log.EventRecordCallback = event;
        log.Context = this;
        consumer_ = OpenTraceW(&log);
        if (consumer_ == INVALID_PROCESSTRACE_HANDLE) {
            auto error = GetLastError();
            stopTrace();
            return error;
        }
        status = EnableTraceEx2(trace_, &networkProvider, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                TRACE_LEVEL_INFORMATION, 0x30, 0, 2000, &enable);
        if (status) {
            stopTrace();
            return status;
        }
        Handle traceDone(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        Handle readEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!traceDone || !readEvent) {
            auto error = GetLastError();
            stopTrace();
            return error;
        }
        DWORD traceResult{};
        std::thread events([&] {
            traceResult = ProcessTrace(&consumer_, 1, nullptr, nullptr);
            SetEvent(traceDone.get());
        });

        char command{};
        DWORD size{};
        OVERLAPPED io{};
        io.hEvent = readEvent.get();
        const bool started = peer.send({wireVersion, FrameKind::Ready});
        bool readPending = false, finish = false, connected = started;
        if (started) {
            if (ReadFile(peer.pipe.get(), &command, 1, &size, &io)) {
                finish = size == 1 && command == finishCommand;
            } else {
                readPending = GetLastError() == ERROR_IO_PENDING;
                connected = readPending;
            }
        }
        const HANDLE waits[]{readEvent.get(), traceDone.get()};
        while (connected && readPending) {
            auto reason = WaitForMultipleObjects(2, waits, FALSE, batchMs);
            if (reason == WAIT_OBJECT_0) {
                readPending = false;
                finish = GetOverlappedResult(peer.pipe.get(), &io, &size, FALSE) &&
                         size == 1 && command == finishCommand;
                break;
            }
            if (reason == WAIT_OBJECT_0 + 1) {
                status = traceResult ? traceResult : ERROR_NOT_READY;
                break;
            }
            if (reason != WAIT_TIMEOUT || !flush(peer, false)) {
                connected = false;
                break;
            }
        }
        if (readPending) {
            CancelIoEx(peer.pipe.get(), &io);
            GetOverlappedResult(peer.pipe.get(), &io, &size, TRUE);
        }
        const auto stopResult = stopSession();
        const bool drain = finish && stopResult == ERROR_SUCCESS;
        if (!drain)
            CloseTrace(consumer_);
        events.join();
        if (drain)
            CloseTrace(consumer_);
        consumer_ = INVALID_PROCESSTRACE_HANDLE;
        if (finish && stopResult && !status)
            status = stopResult;
        if (drain && flush(peer, true))
            peer.send({wireVersion, FrameKind::Finished});
        else if (status)
            flush(peer, true);
        ReleaseMutex(instance.get());
        return status;
    }

  private:
    std::wstring sid_;
    DWORD session_{};
    std::wstring name_;
    TraceProperties properties_;
    TRACEHANDLE trace_{}, consumer_{INVALID_PROCESSTRACE_HANDLE};
    ULONG eventsLost_{}, buffersLost_{};
    uint32_t lastLossCheck_{};
    LocalDate date_;
    unsigned generation_{1};
    std::mutex mutex_;
    std::unordered_map<DWORD, Process> processes_;
    std::map<BucketKey, NetworkBytes> totals_;
    std::set<uint32_t> incomplete_;
    bool collectorError_{}, lossStatsIncomplete_{};

    ULONG stopSession() {
        if (!trace_)
            return ERROR_SUCCESS;
        auto result = ControlTraceW(trace_, nullptr, &properties_.value, EVENT_TRACE_CONTROL_STOP);
        if (result == ERROR_MORE_DATA) {
            // STOP completed, but the entire statistics/name result did not fit.
            lossStatsIncomplete_ = true;
            result = ERROR_SUCCESS;
        }
        if (!result || result == ERROR_WMI_INSTANCE_NOT_FOUND)
            trace_ = 0;
        return result;
    }

    void stopTrace() {
        stopSession();
        // Closing a real-time consumer asks ProcessTrace to finish its queued buffers.
        if (consumer_ != INVALID_PROCESSTRACE_HANDLE) {
            CloseTrace(consumer_);
            consumer_ = INVALID_PROCESSTRACE_HANDLE;
        }
    }

    static void WINAPI event(PEVENT_RECORD record) noexcept {
        if (!IsEqualGUID(record->EventHeader.ProviderId, networkProvider) || !record->UserContext)
            return;
        auto &self = *static_cast<Collector *>(record->UserContext);
        std::lock_guard lock(self.mutex_);
        try {
            self.record(*record);
        } catch (...) {
            self.collectorError_ = true;
        }
    }

    Process openProcess(DWORD pid, uint64_t now) const {
        Process entry;
        entry.seenThrough = now;
        DWORD session{};
        if (!ProcessIdToSessionId(pid, &session)) {
            entry.uncertain = true;
            return entry;
        }
        if (session != session_)
            return entry;
        entry.uncertain = true;
        entry.process.reset(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
        if (!entry.process)
            return entry;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(entry.process.get(), &created, &exited, &kernel, &user))
            return entry;
        entry.created = asTicks(created);
        entry.exited = asTicks(exited);
        HANDLE token{};
        if (!OpenProcessToken(entry.process.get(), TOKEN_QUERY, &token))
            return entry;
        DWORD tokenSession{};
        auto owner = tokenUserSid(Handle(token).get(), &tokenSession);
        entry.uncertain = owner.empty();
        entry.owned = owner == sid_ && tokenSession == session_;
        if (entry.owned) {
            wchar_t path[1024]{}, appId[512]{};
            DWORD length = static_cast<DWORD>(std::size(path));
            if (QueryFullProcessImageNameW(entry.process.get(), 0, path, &length))
                entry.path.assign(path, length);
            UINT32 idLength = static_cast<UINT32>(std::size(appId));
            if (GetApplicationUserModelId(entry.process.get(), &idLength, appId) == ERROR_SUCCESS &&
                idLength > 0 && idLength <= std::size(appId))
                entry.appId.assign(appId, idLength - 1);
        }
        return entry;
    }

    Process &source(DWORD pid, uint64_t eventTime) {
        auto found = processes_.find(pid);
        if (found != processes_.end()) {
            auto &entry = found->second;
            if (eventTime <= entry.seenThrough && (!entry.exited || eventTime <= entry.exited))
                return entry;
            const auto now = clockTicks();
            if (!entry.process && now - std::min(now, entry.seenThrough) < 10000000)
                return entry;
            if (entry.process) {
                // The buffered events before 'now' are covered by this lifetime check.
                if (WaitForSingleObject(entry.process.get(), 0) == WAIT_TIMEOUT) {
                    entry.seenThrough = now;
                    return entry;
                }
                FILETIME created{}, exited{}, kernel{}, user{};
                if (GetProcessTimes(entry.process.get(), &created, &exited, &kernel, &user)) {
                    entry.exited = asTicks(exited);
                    if (entry.exited && eventTime <= entry.exited) {
                        entry.seenThrough = now;
                        return entry;
                    }
                }
                entry.process.reset();
            }
            entry = openProcess(pid, now);
            return entry;
        }
        if (processes_.size() >= processLimit)
            processes_.erase(processes_.begin());
        return processes_.try_emplace(pid, openProcess(pid, clockTicks())).first->second;
    }

    void record(const EVENT_RECORD &record) {
        Packet packet;
        const auto id = record.EventHeader.EventDescriptor.Id;
        const auto version = record.EventHeader.EventDescriptor.Version;
        if (!decodePacket(id, version, record.UserData, record.UserDataLength, packet)) {
            if (std::ranges::find(packetIds, id) != std::end(packetIds) &&
                (version != 0 || record.UserDataLength < 8 + 2 * addressBytes(id)))
                collectorError_ = true;
            return;
        }
        const auto time = static_cast<uint64_t>(record.EventHeader.TimeStamp.QuadPart);
        auto &entry = source(packet.pid, time);
        if (!entry.owned && !entry.uncertain)
            return;
        const auto day = date_(time);
        if (!validDay(day)) {
            collectorError_ = true;
            return;
        }
        if (!entry.owned || time < entry.created) {
            incomplete_.insert(day);
            return;
        }
        if (entry.generation != generation_ || entry.lastDay != day) {
            BucketKey key(day, entry.path, entry.appId);
            if (totals_.size() >= bucketLimit && !totals_.contains(key)) {
                incomplete_.insert(day);
                key = BucketKey(day, L"", L"");
            }
            entry.lastBucket = &totals_[std::move(key)];
            entry.generation = generation_;
            entry.lastDay = day;
        }
        *entry.lastBucket += packet.sent ? NetworkBytes{packet.size, 0}
                                         : NetworkBytes{0, packet.size};
    }

    bool flush(const Peer &peer, bool stopped) {
        const bool queryFailed = !stopped &&
            ControlTraceW(trace_, nullptr, &properties_.value, EVENT_TRACE_CONTROL_QUERY) != ERROR_SUCCESS;
        const auto day = currentDay();
        decltype(totals_) totals;
        decltype(incomplete_) incomplete;
        {
            std::lock_guard lock(mutex_);
            if (queryFailed || lossStatsIncomplete_ || collectorError_ ||
                properties_.value.EventsLost != eventsLost_ ||
                properties_.value.RealTimeBuffersLost != buffersLost_) {
                if (validDay(day))
                    incomplete_.insert(day);
                if (validDay(lastLossCheck_))
                    incomplete_.insert(lastLossCheck_);
                collectorError_ = false;
                eventsLost_ = properties_.value.EventsLost;
                buffersLost_ = properties_.value.RealTimeBuffersLost;
            }
            lastLossCheck_ = day;
            totals.swap(totals_);
            incomplete.swap(incomplete_);
            ++generation_;
        }
        for (const auto &[key, bytes] : totals) {
            const auto &[date, path, appId] = key;
            Frame frame{wireVersion, FrameKind::Usage, date, 0, bytes};
            wcscpy_s(frame.path, path.c_str());
            wcscpy_s(frame.appId, appId.c_str());
            if (!peer.send(frame))
                return false;
        }
        for (auto date : incomplete)
            if (!peer.send({wireVersion, FrameKind::Incomplete, date}))
                return false;
        return true;
    }
};
} // namespace

int collectorMain(const std::wstring &sid, DWORD session) {
    if (currentUserSid() != L"S-1-5-18" || collectorPath(sid).empty() || session == 0)
        return ERROR_ACCESS_DENIED;
    Peer peer{openPeer(sid, session)};
    if (!peer.pipe)
        return ERROR_NO_DATA;
    try {
        auto error = Collector(sid, session).run(peer);
        if (error)
            peer.send({wireVersion, FrameKind::Error, 0, error});
        return static_cast<int>(error);
    } catch (...) {
        peer.send({wireVersion, FrameKind::Error, 0, ERROR_NOT_ENOUGH_MEMORY});
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}
} // namespace tt::network

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    int count{};
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args || count != 3) {
        LocalFree(args);
        return ERROR_INVALID_PARAMETER;
    }
    std::wstring sid(args[1]), sessionText(args[2]);
    LocalFree(args);
    if (sessionText.empty() || sessionText.size() > 9 ||
        sessionText.find_first_not_of(L"0123456789") != std::wstring::npos)
        return ERROR_INVALID_PARAMETER;
    return tt::network::collectorMain(sid, static_cast<DWORD>(std::stoul(sessionText)));
}
