#pragma once
#define NOMINMAX
#include <windows.h>
#include <TlHelp32.h>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "../sharepool.h"
#include "../live_attach.h"
#include "../recovery.h"
#include "../lock_diagnostics.h"
#include "../settings.h"

namespace webui::watcher {

struct CandidateProcess {
    DWORD pid = 0;
    std::string exeName;
    std::string fullPath;
    bool validClient = false;
    std::string missingFiles;
    unsigned long long startTimeTicks = 0;
    bool alreadyAttached = false;
};

struct LiveLogLine {
    unsigned long long seq = 0;
    std::string stream; // "stdout", "stderr", "watcher"
    std::string text;
};

struct TelemetrySnapshot {
    bool liveMappingAvailable = false;
    bool poolMappingAvailable = false;
    int liveStatus = 0;      // 0=requested, 1=native ready, 2=managed ready, -1=failed
    unsigned long liveError = 0;
    int liveContractMode = -1;   // 0=Strict, 1=Adaptive
    int liveContractStatus = 0;  // 0=not validated, 1=ExactMatch, 2=AdaptiveMatch

    bool backendReady = false;
    bool hookAttached = false;
    bool heartbeatFresh = false;
    bool hookHeartbeatFresh = false;
    int recoveryState = 0;
    std::string recoveryStateName = "running";
    int epoch = 0;
    int recoveries = 0;
    std::string recoverySource = "unknown";
    std::string recoveryStale = "none";
    unsigned long recoveryAgeMs = 0;
    bool diagnosticsEnabled = false;
    int queueDepth = 0;
    int queueCapacity = EVENT_POOL_SIZE;
    long stateLockWaitMaxUs = 0;
    long stateLockHoldMaxUs = 0;
    long nativeCallMaxUs = 0;
    std::string nativeCallMaxName = "none";

    // Parsed from backend stdout periodic summaries
    unsigned long long samplesLoaded = 0;
    unsigned long long playRequests = 0;
    unsigned long long starts = 0;
    unsigned long long finished = 0;
    unsigned long long missingSamples = 0;
    unsigned long long staleRejected = 0;

    unsigned long long queueLatencyCount = 0;
    double queueLatencyP50 = 0.0;
    double queueLatencyP95 = 0.0;
    double queueLatencyMax = 0.0;
};

struct WatcherSnapshot {
    std::string state = "idle"; // idle, watching, attaching, ready, fault
    std::string targetProcess = "osu!";
    bool diagnosticsOptIn = false;
    bool externalWatcherRunning = false;
    DWORD attachedPid = 0;
    std::string attachedExePath;
    unsigned long long attachCount = 0;
    bool ready = false;
    std::string contractVerdict; // "", "verified", "adaptive", "failed"
    std::string deviceInfoLine;
    std::string bufferDurationLine;
    std::string lastEventMessage;
    std::string lastError;
    int lastExitCode = 0;
    std::vector<std::string> lastStderrTail;
    std::string currentStdoutLog;
    std::string currentStderrLog;
    std::string currentManagedLog;
    unsigned long long revision = 1;
    TelemetrySnapshot telemetry;
};

inline std::wstring utf8ToWide(const std::string &s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(size_t(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), len);
    return out;
}

inline std::string wideToUtf8(const std::wstring &s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(size_t(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::string normalizeProcessName(std::string input) {
    while (!input.empty() && (input.front() == ' ' || input.front() == '\t')) input.erase(input.begin());
    while (!input.empty() && (input.back() == ' ' || input.back() == '\t' || input.back() == '\r' || input.back() == '\n')) input.pop_back();
    if (input.size() > 4) {
        std::string tail = input.substr(input.size() - 4);
        for (char &c : tail) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (tail == ".exe") input.resize(input.size() - 4);
    }
    return input;
}

inline bool isValidProcessName(const std::string &name) {
    if (name.empty() || name.size() > 128) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            return false;
    }
    return true;
}

inline bool fileExistsLeaf(const std::wstring &path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

inline bool isPeFile(const std::wstring &path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    char hdr[2] = {};
    DWORD got = 0;
    bool ok = ReadFile(f, hdr, 2, &got, nullptr) && got == 2 && hdr[0] == 'M' && hdr[1] == 'Z';
    CloseHandle(f);
    return ok;
}

inline std::vector<CandidateProcess> scanProcesses(const std::string &processBaseName, const std::set<std::string> *seen = nullptr) {
    std::vector<CandidateProcess> results;
    std::string norm = normalizeProcessName(processBaseName);
    if (!isValidProcessName(norm)) return results;
    std::wstring targetExe = utf8ToWide(norm + ".exe");

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return results;

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, targetExe.c_str()) != 0) continue;
            CandidateProcess cand;
            cand.pid = pe.th32ProcessID;
            cand.exeName = wideToUtf8(pe.szExeFile);

            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (hProc) {
                wchar_t pathBuf[32768];
                DWORD pathLen = 32768;
                if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &pathLen) && pathLen > 0) {
                    std::wstring full(pathBuf, pathLen);
                    cand.fullPath = wideToUtf8(full);
                    size_t slash = full.find_last_of(L"\\/");
                    if (slash != std::wstring::npos) {
                        std::wstring dir = full.substr(0, slash + 1);
                        const wchar_t *required[] = { L"osu!.dll", L"osu.Game.dll", L"osu.Framework.dll", L"coreclr.dll", L"hostfxr.dll" };
                        std::vector<std::string> missing;
                        for (const wchar_t *req : required) {
                            std::wstring fullReq = dir + req;
                            if (!fileExistsLeaf(fullReq) || !isPeFile(fullReq)) {
                                missing.push_back(wideToUtf8(req));
                            }
                        }
                        cand.validClient = missing.empty();
                        for (size_t i = 0; i < missing.size(); ++i) {
                            if (i) cand.missingFiles += ", ";
                            cand.missingFiles += missing[i];
                        }
                    }
                }
                FILETIME createFt = {}, exitFt = {}, kernelFt = {}, userFt = {};
                if (GetProcessTimes(hProc, &createFt, &exitFt, &kernelFt, &userFt)) {
                    ULARGE_INTEGER uli;
                    uli.LowPart = createFt.dwLowDateTime;
                    uli.HighPart = createFt.dwHighDateTime;
                    cand.startTimeTicks = uli.QuadPart;
                }
                CloseHandle(hProc);
            }
            if (seen) {
                std::string id = std::to_string(cand.pid) + ":" + std::to_string(cand.startTimeTicks);
                cand.alreadyAttached = seen->count(id) > 0;
            }
            results.push_back(std::move(cand));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return results;
}

inline bool isExternalWatcherActive(bool weHoldMutex) {
    if (weHoldMutex) return false;
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\OsuAsioStandaloneWatcher");
    if (!m) return false;
    DWORD w = WaitForSingleObject(m, 0);
    if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) {
        ReleaseMutex(m);
        CloseHandle(m);
        return false;
    }
    CloseHandle(m);
    return true;
}

inline std::string recoveryPhaseName(LONG phase) {
    switch (phase) {
    case RECOVERY_RUNNING: return "running";
    case RECOVERY_REQUESTED: return "requested";
    case RECOVERY_BACKEND_STOPPED: return "backend_stopped";
    case RECOVERY_REPLAYING: return "replaying";
    case RECOVERY_RECORDING: return "recording";
    default: return "unknown";
    }
}

class StandaloneController {
    std::wstring rootDir_;
    mutable std::mutex mutex_;
    WatcherSnapshot state_;
    std::deque<LiveLogLine> liveLogs_;
    unsigned long long nextLogSeq_ = 1;
    std::set<std::string> seenIdentities_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> holdsMutex_{ false };
    DWORD requestedSpecificPid_ = 0;
    HANDLE activeBackendProcess_ = nullptr;
    DWORD activeBackendThreadId_ = 0;
    std::thread worker_;

    void pushLogLocked(const std::string &stream, const std::string &line) {
        LiveLogLine entry;
        entry.seq = nextLogSeq_++;
        entry.stream = stream;
        entry.text = line;
        liveLogs_.push_back(std::move(entry));
        while (liveLogs_.size() > 600) liveLogs_.pop_front();
        ++state_.revision;
    }

    void parseBackendStdoutLineLocked(const std::string &line) {
        if (line.find("[ASIO_READY]") != std::string::npos) {
            state_.ready = true;
            state_.state = "ready";
            state_.lastEventMessage = line;
        }
        if (line.find("[Verified Contract]") != std::string::npos) {
            state_.contractVerdict = "verified";
            state_.lastEventMessage = line;
        } else if (line.find("[Compat/Adaptive]") != std::string::npos) {
            state_.contractVerdict = "adaptive";
            state_.lastEventMessage = line;
        }
        if (line.find("[FMOD]") != std::string::npos) {
            if (line.find("Hz") != std::string::npos && (line.find("buffer") != std::string::npos || line.find("L/R") != std::string::npos)) {
                state_.deviceInfoLine = line;
            } else if (line.find("ms") != std::string::npos) {
                state_.bufferDurationLine = line;
            }
        }
        if (line.find("[ASIO config]") != std::string::npos) {
            state_.lastEventMessage = line;
        }
        // Parse [ASIO status] ready=%ld samples=%llu PLAY=%llu started=%llu finished=%llu missingSample=%llu staleRejected=%llu
        if (auto pos = line.find("[ASIO status] ready="); pos != std::string::npos) {
            long readyVal = 0;
            unsigned long long samples = 0, play = 0, started = 0, fin = 0, miss = 0, stale = 0;
            if (sscanf(line.c_str() + pos,
                       "[ASIO status] ready=%ld samples=%llu PLAY=%llu started=%llu finished=%llu missingSample=%llu staleRejected=%llu",
                       &readyVal, &samples, &play, &started, &fin, &miss, &stale) == 7) {
                state_.telemetry.samplesLoaded = samples;
                state_.telemetry.playRequests = play;
                state_.telemetry.starts = started;
                state_.telemetry.finished = fin;
                state_.telemetry.missingSamples = miss;
                state_.telemetry.staleRejected = stale;
            }
        }
        // Parse [ASIO status] queue_start_ms n=%zu p50=%.4f p95=%.4f max=%.4f
        if (auto pos = line.find("[ASIO status] queue_start_ms "); pos != std::string::npos) {
            unsigned long long n = 0;
            double p50 = 0, p95 = 0, mx = 0;
            if (sscanf(line.c_str() + pos,
                       "[ASIO status] queue_start_ms n=%llu p50=%lf p95=%lf max=%lf",
                       &n, &p50, &p95, &mx) == 4) {
                state_.telemetry.queueLatencyCount = n;
                state_.telemetry.queueLatencyP50 = p50;
                state_.telemetry.queueLatencyP95 = p95;
                state_.telemetry.queueLatencyMax = mx;
            }
        }
        // Parse [ASIO lock] wait_max_us=%ld hold_max_us=%ld native_max_us=%ld native=%s
        if (auto pos = line.find("[ASIO lock] "); pos != std::string::npos) {
            long w = 0, h = 0, n = 0;
            char nativeName[64] = {};
            if (sscanf(line.c_str() + pos,
                       "[ASIO lock] wait_max_us=%ld hold_max_us=%ld native_max_us=%ld native=%63s",
                       &w, &h, &n, nativeName) >= 3) {
                state_.telemetry.stateLockWaitMaxUs = w;
                state_.telemetry.stateLockHoldMaxUs = h;
                state_.telemetry.nativeCallMaxUs = n;
                if (nativeName[0]) state_.telemetry.nativeCallMaxName = nativeName;
            }
        }
    }

    void pollSharedMemoryTelemetry(DWORD pid) {
        if (!pid) return;
        TelemetrySnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = state_.telemetry;
        }
        snap.liveMappingAvailable = false;
        snap.poolMappingAvailable = false;

        char liveName[80];
        asioLiveMapName(liveName, pid);
        HANDLE hLive = OpenFileMappingA(FILE_MAP_READ, FALSE, liveName);
        if (hLive) {
            const auto *live = static_cast<const AsioLiveAttach *>(MapViewOfFile(hLive, FILE_MAP_READ, 0, 0, sizeof(AsioLiveAttach)));
            if (live && live->magic == ASIO_LIVE_MAGIC && live->pid == pid) {
                snap.liveMappingAvailable = true;
                snap.liveStatus = int(live->status);
                snap.liveError = static_cast<unsigned long>(live->error);
                snap.liveContractMode = int(live->contractMode);
                snap.liveContractStatus = int(live->contractStatus);
            }
            if (live) UnmapViewOfFile(live);
            CloseHandle(hLive);
        }

        char poolName[128];
        snprintf(poolName, sizeof(poolName), "Local\\OsuAsioV2_%lu", static_cast<unsigned long>(pid));
        HANDLE hPool = OpenFileMappingA(FILE_MAP_READ, FALSE, poolName);
        if (hPool) {
            const auto *pool = static_cast<const sharepool *>(MapViewOfFile(hPool, FILE_MAP_READ, 0, 0, sizeof(sharepool)));
            if (pool && pool->magic == ASIO_PROTOCOL_MAGIC && pool->targetPid == pid) {
                DWORD now = GetTickCount();
                snap.poolMappingAvailable = true;
                snap.backendReady = pool->backendReady != 0;
                snap.hookAttached = pool->hookAttached != 0;
                snap.heartbeatFresh = pool->heartbeat != 0 && asio::heartbeatFresh(DWORD(pool->heartbeat), now);
                snap.hookHeartbeatFresh = !pool->hookAttached || (pool->hookHeartbeat != 0 && asio::heartbeatFresh(DWORD(pool->hookHeartbeat), now));
                snap.recoveryState = int(pool->recoveryState);
                snap.recoveryStateName = recoveryPhaseName(pool->recoveryState);
                snap.epoch = int(pool->epoch);
                snap.recoveries = int(pool->recoveries);
                snap.recoverySource = asio::recoverySourceName(pool->recoverySource);
                snap.recoveryStale = asio::recoveryStaleName(pool->recoveryStale);
                snap.recoveryAgeMs = static_cast<unsigned long>(pool->recoveryAgeMs);
                snap.diagnosticsEnabled = pool->diagnosticsEnabled != 0;
                LONG h = pool->head;
                LONG t = pool->tail;
                if (h >= 0 && h < EVENT_POOL_SIZE && t >= 0 && t < EVENT_POOL_SIZE) {
                    snap.queueDepth = int((t - h + EVENT_POOL_SIZE) % EVENT_POOL_SIZE);
                }
                snap.stateLockWaitMaxUs = pool->stateLockWaitMaxUs;
                snap.stateLockHoldMaxUs = pool->stateLockHoldMaxUs;
                snap.nativeCallMaxUs = pool->nativeCallMaxUs;
                snap.nativeCallMaxName = asio::nativeCallName(pool->nativeCallMaxId);
            }
            if (pool) UnmapViewOfFile(pool);
            CloseHandle(hPool);
        }

        std::lock_guard<std::mutex> lock(mutex_);
        state_.telemetry = snap;
        if (snap.liveMappingAvailable) {
            if (snap.liveContractStatus == 1) state_.contractVerdict = "verified";
            else if (snap.liveContractStatus == 2) state_.contractVerdict = "adaptive";
            else if (snap.liveStatus < 0) state_.contractVerdict = "failed";
        }
    }

    static std::string readNewChunk(HANDLE file, LARGE_INTEGER &offset) {
        if (file == INVALID_HANDLE_VALUE) return {};
        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(file, &size) || size.QuadPart <= offset.QuadPart) return {};
        LONGLONG avail = size.QuadPart - offset.QuadPart;
        if (avail > 65536) avail = 65536;
        if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) return {};
        std::string buf(size_t(avail), '\0');
        DWORD got = 0;
        if (!ReadFile(file, buf.data(), DWORD(avail), &got, nullptr) || got == 0) return {};
        offset.QuadPart += got;
        buf.resize(got);
        return buf;
    }

    static void consumeLines(std::string &pending, const std::string &chunk, std::vector<std::string> &outLines) {
        pending += chunk;
        // Strip leading UTF-8 BOM if present at very start
        if (pending.size() >= 3 && static_cast<unsigned char>(pending[0]) == 0xEF &&
            static_cast<unsigned char>(pending[1]) == 0xBB && static_cast<unsigned char>(pending[2]) == 0xBF) {
            pending.erase(0, 3);
        }
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            outLines.push_back(std::move(line));
        }
    }

    static std::wstring buildChildEnvironment(bool enableTrace, bool enableDiagnostics) {
        std::map<std::wstring, std::wstring> envMap;
        LPWCH envBlock = GetEnvironmentStringsW();
        if (envBlock) {
            const wchar_t *p = envBlock;
            while (*p) {
                std::wstring entry(p);
                p += entry.size() + 1;
                size_t eq = entry.find(L'=', 1);
                if (eq != std::wstring::npos) {
                    std::wstring k = entry.substr(0, eq);
                    std::wstring v = entry.substr(eq + 1);
                    envMap[k] = v;
                }
            }
            FreeEnvironmentStringsW(envBlock);
        }
        // Remove case-insensitive duplicates for our controlled keys
        auto eraseKey = [&](const wchar_t *target) {
            for (auto it = envMap.begin(); it != envMap.end();) {
                if (_wcsicmp(it->first.c_str(), target) == 0) it = envMap.erase(it);
                else ++it;
            }
        };
        eraseKey(L"ASIO_STANDALONE_ENABLE");
        eraseKey(L"ASIO_PLAYBACK_TRACE");
        eraseKey(L"ASIO_DIAGNOSTICS");
        envMap[L"ASIO_STANDALONE_ENABLE"] = L"1";
        if (enableTrace) envMap[L"ASIO_PLAYBACK_TRACE"] = L"1";
        if (enableDiagnostics) envMap[L"ASIO_DIAGNOSTICS"] = L"1";

        std::wstring result;
        for (const auto &kv : envMap) {
            result += kv.first;
            result.push_back(L'=');
            result += kv.second;
            result.push_back(L'\0');
        }
        result.push_back(L'\0');
        return result;
    }

    void terminateOwnedBackend() {
        HANDLE hProc = nullptr;
        DWORD tid = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            hProc = activeBackendProcess_;
            tid = activeBackendThreadId_;
        }
        if (!hProc) return;
        // Politely request WM_QUIT so asio_backend.exe cleanly releases ASIO & flushes logs.
        if (tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
        if (WaitForSingleObject(hProc, 2500) == WAIT_TIMEOUT) {
            TerminateProcess(hProc, 1);
            WaitForSingleObject(hProc, 2000);
        }
    }

    void runLoop() {
        HANDLE hMutex = CreateMutexW(nullptr, FALSE, L"Local\\OsuAsioStandaloneWatcher");
        if (!hMutex) {
            std::lock_guard<std::mutex> lock(mutex_);
            state_.state = "fault";
            state_.lastError = "Cannot create watcher mutex.";
            running_ = false;
            return;
        }
        DWORD waitRes = WaitForSingleObject(hMutex, 0);
        if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_ABANDONED) {
            CloseHandle(hMutex);
            std::lock_guard<std::mutex> lock(mutex_);
            state_.state = "idle";
            state_.externalWatcherRunning = true;
            state_.lastError = "Another standalone ASIO watcher is already running.";
            pushLogLocked("watcher", state_.lastError);
            running_ = false;
            return;
        }
        holdsMutex_ = true;

        std::wstring logsDir = rootDir_ + L"logs";
        CreateDirectoryW(logsDir.c_str(), nullptr);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_.state = "watching";
            state_.externalWatcherRunning = false;
            state_.lastError.clear();
            pushLogLocked("watcher", "Watcher started for " + state_.targetProcess + ".exe");
        }

        while (!stopRequested_) {
            std::string targetName;
            bool diagOpt = false;
            DWORD specificPid = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                targetName = state_.targetProcess;
                diagOpt = state_.diagnosticsOptIn;
                specificPid = requestedSpecificPid_;
            }

            std::set<std::string> seenCopy;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                seenCopy = seenIdentities_;
            }
            auto candidates = scanProcesses(targetName, &seenCopy);
            CandidateProcess chosen;
            bool found = false;
            for (const auto &c : candidates) {
                if (specificPid && c.pid != specificPid) continue;
                if (c.alreadyAttached) continue;
                std::string id = std::to_string(c.pid) + ":" + std::to_string(c.startTimeTicks);
                if (!c.validClient) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    seenIdentities_.insert(id);
                    continue;
                }
                chosen = c;
                found = true;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    seenIdentities_.insert(id);
                }
                break;
            }

            if (!found) {
                Sleep(250);
                continue;
            }

            // Prepare log files and launch asio_backend.exe --live --attach-pid <pid>
            SYSTEMTIME st = {};
            GetLocalTime(&st);
            char stamp[64];
            snprintf(stamp, sizeof(stamp), "%04u%02u%02u-%02u%02u%02u-%03u",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
            std::string baseName = "attach-" + std::to_string(chosen.pid) + "-" + stamp;
            std::string stdoutRel = baseName + ".stdout.log";
            std::string stderrRel = baseName + ".stderr.log";
            std::string managedRel = "managed-" + std::to_string(chosen.pid) + ".log";
            std::wstring stdoutPath = logsDir + L"\\" + utf8ToWide(stdoutRel);
            std::wstring stderrPath = logsDir + L"\\" + utf8ToWide(stderrRel);

            SECURITY_ATTRIBUTES sa = {};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;

            HANDLE hOutWrite = CreateFileW(stdoutPath.c_str(), GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            HANDLE hErrWrite = CreateFileW(stderrPath.c_str(), GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hOutWrite == INVALID_HANDLE_VALUE || hErrWrite == INVALID_HANDLE_VALUE) {
                if (hOutWrite != INVALID_HANDLE_VALUE) CloseHandle(hOutWrite);
                if (hErrWrite != INVALID_HANDLE_VALUE) CloseHandle(hErrWrite);
                std::lock_guard<std::mutex> lock(mutex_);
                state_.lastError = "Failed to open log files in logs/ directory.";
                pushLogLocked("watcher", state_.lastError);
                Sleep(1000);
                continue;
            }

            std::wstring backendExe = rootDir_ + L"asio_backend.exe";
            if (!fileExistsLeaf(backendExe)) {
                CloseHandle(hOutWrite);
                CloseHandle(hErrWrite);
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = "fault";
                state_.lastError = "Missing asio_backend.exe beside WebUI executable.";
                pushLogLocked("watcher", state_.lastError);
                break;
            }

            bool traceEnabled = fileExistsLeaf(rootDir_ + L"playback-trace.enabled");
            std::wstring envBlock = buildChildEnvironment(traceEnabled, diagOpt);
            std::wstring cmdLine = L"\"" + backendExe + L"\" --live --attach-pid " + std::to_wstring(chosen.pid);

            STARTUPINFOW si = {};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = hOutWrite;
            si.hStdError = hErrWrite;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

            PROCESS_INFORMATION pi = {};
            BOOL created = CreateProcessW(
                backendExe.c_str(),
                cmdLine.data(),
                nullptr,
                nullptr,
                TRUE,
                CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                envBlock.data(),
                rootDir_.c_str(),
                &si,
                &pi);

            // Parent no longer needs the write handles once child inherited them
            CloseHandle(hOutWrite);
            CloseHandle(hErrWrite);

            if (!created) {
                DWORD err = GetLastError();
                std::lock_guard<std::mutex> lock(mutex_);
                state_.lastError = "Failed to start asio_backend.exe (Win32 error " + std::to_string(err) + ")";
                pushLogLocked("watcher", state_.lastError);
                Sleep(1000);
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                activeBackendProcess_ = pi.hProcess;
                activeBackendThreadId_ = pi.dwThreadId;
                state_.state = "attaching";
                state_.attachedPid = chosen.pid;
                state_.attachedExePath = chosen.fullPath;
                ++state_.attachCount;
                state_.ready = false;
                state_.contractVerdict.clear();
                state_.deviceInfoLine.clear();
                state_.bufferDurationLine.clear();
                state_.lastError.clear();
                state_.lastStderrTail.clear();
                state_.currentStdoutLog = stdoutRel;
                state_.currentStderrLog = stderrRel;
                state_.currentManagedLog = managedRel;
                state_.telemetry = TelemetrySnapshot{};
                pushLogLocked("watcher", "Found client PID=" + std::to_string(chosen.pid) + " (" + chosen.fullPath + ")");
            }

            HANDLE hOutRead = CreateFileW(stdoutPath.c_str(), GENERIC_READ,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            HANDLE hErrRead = CreateFileW(stderrPath.c_str(), GENERIC_READ,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            LARGE_INTEGER outOff = {}, errOff = {};
            std::string outPending, errPending;

            while (WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT) {
                if (stopRequested_) {
                    terminateOwnedBackend();
                    break;
                }
                std::vector<std::string> outLines, errLines;
                consumeLines(outPending, readNewChunk(hOutRead, outOff), outLines);
                consumeLines(errPending, readNewChunk(hErrRead, errOff), errLines);
                if (!outLines.empty() || !errLines.empty()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    for (const auto &l : outLines) {
                        parseBackendStdoutLineLocked(l);
                        pushLogLocked("stdout", l);
                    }
                    for (const auto &l : errLines) {
                        pushLogLocked("stderr", l);
                        state_.lastStderrTail.push_back(l);
                        while (state_.lastStderrTail.size() > 10) state_.lastStderrTail.erase(state_.lastStderrTail.begin());
                    }
                }
                pollSharedMemoryTelemetry(chosen.pid);
            }

            WaitForSingleObject(pi.hProcess, 2000);
            DWORD exitCode = 1;
            GetExitCodeProcess(pi.hProcess, &exitCode);

            // Drain final bytes
            std::vector<std::string> finalOut, finalErr;
            consumeLines(outPending, readNewChunk(hOutRead, outOff), finalOut);
            consumeLines(errPending, readNewChunk(hErrRead, errOff), finalErr);
            if (!outPending.empty()) finalOut.push_back(outPending);
            if (!errPending.empty()) finalErr.push_back(errPending);

            if (hOutRead != INVALID_HANDLE_VALUE) CloseHandle(hOutRead);
            if (hErrRead != INVALID_HANDLE_VALUE) CloseHandle(hErrRead);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (const auto &l : finalOut) {
                    parseBackendStdoutLineLocked(l);
                    pushLogLocked("stdout", l);
                }
                for (const auto &l : finalErr) {
                    pushLogLocked("stderr", l);
                    state_.lastStderrTail.push_back(l);
                    while (state_.lastStderrTail.size() > 10) state_.lastStderrTail.erase(state_.lastStderrTail.begin());
                }
                state_.lastExitCode = int(exitCode);
                bool wasReady = state_.ready;
                if (stopRequested_) {
                    pushLogLocked("watcher", "Stopped backend; ASIO device released.");
                } else if (exitCode != 0 || !wasReady) {
                    state_.lastError = "Attachment failed or stopped (exit=" + std::to_string(exitCode) + ")";
                    pushLogLocked("watcher", state_.lastError);
                } else {
                    pushLogLocked("watcher", "Game exited; ASIO device released. Continuing watch.");
                }
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                activeBackendProcess_ = nullptr;
                activeBackendThreadId_ = 0;
                state_.attachedPid = 0;
                state_.ready = false;
                state_.telemetry.liveMappingAvailable = false;
                state_.telemetry.poolMappingAvailable = false;
                state_.telemetry.backendReady = false;
                state_.telemetry.hookAttached = false;
                state_.state = stopRequested_ ? "idle" : "watching";
                requestedSpecificPid_ = 0;
                ++state_.revision;
            }
        }

        if (holdsMutex_) {
            ReleaseMutex(hMutex);
            holdsMutex_ = false;
        }
        CloseHandle(hMutex);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_.state != "fault") state_.state = "idle";
            ++state_.revision;
        }
        running_ = false;
    }

public:
    explicit StandaloneController(std::wstring rootDir) : rootDir_(std::move(rootDir)) {
        if (!rootDir_.empty() && rootDir_.back() != L'\\' && rootDir_.back() != L'/')
            rootDir_.push_back(L'\\');
    }

    ~StandaloneController() {
        stop();
    }

    bool start(const std::string &processName, bool diagnosticsOptIn, DWORD specificPid, std::string &errorOut) {
        std::string norm = normalizeProcessName(processName.empty() ? "osu!" : processName);
        if (!isValidProcessName(norm)) {
            errorOut = "Invalid process file name.";
            return false;
        }
        if (running_) {
            // Update target if already watching idle
            std::lock_guard<std::mutex> lock(mutex_);
            state_.targetProcess = norm;
            state_.diagnosticsOptIn = diagnosticsOptIn;
            if (specificPid) {
                requestedSpecificPid_ = specificPid;
                // Allow explicit re-attempt if user specifically selected a PID
                for (auto it = seenIdentities_.begin(); it != seenIdentities_.end();) {
                    if (it->rfind(std::to_string(specificPid) + ":", 0) == 0) it = seenIdentities_.erase(it);
                    else ++it;
                }
            }
            ++state_.revision;
            return true;
        }
        if (worker_.joinable()) worker_.join();
        if (isExternalWatcherActive(false)) {
            errorOut = "Another standalone ASIO watcher window is already running.";
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_.targetProcess = norm;
            state_.diagnosticsOptIn = diagnosticsOptIn;
            state_.lastError.clear();
            requestedSpecificPid_ = specificPid;
            if (specificPid) {
                for (auto it = seenIdentities_.begin(); it != seenIdentities_.end();) {
                    if (it->rfind(std::to_string(specificPid) + ":", 0) == 0) it = seenIdentities_.erase(it);
                    else ++it;
                }
            }
        }
        stopRequested_ = false;
        running_ = true;
        worker_ = std::thread(&StandaloneController::runLoop, this);
        return true;
    }

    void stop() {
        stopRequested_ = true;
        terminateOwnedBackend();
        if (worker_.joinable()) worker_.join();
        running_ = false;
    }

    bool isAttached() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_.attachedPid != 0 || activeBackendProcess_ != nullptr;
    }

    WatcherSnapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        WatcherSnapshot s = state_;
        s.externalWatcherRunning = isExternalWatcherActive(holdsMutex_);
        return s;
    }

    std::vector<LiveLogLine> logsSince(unsigned long long afterSeq, size_t maxCount = 200) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<LiveLogLine> out;
        for (const auto &entry : liveLogs_) {
            if (entry.seq > afterSeq) {
                out.push_back(entry);
                if (out.size() >= maxCount) break;
            }
        }
        return out;
    }
};

} // namespace webui::watcher
