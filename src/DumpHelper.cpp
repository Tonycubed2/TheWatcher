// Version 17: one-shot dump writer AND persistent independent watchdog.
// --watch <pid> <mapping> <directory>; --capture <pid> <folder> <level> <mapping>
// --waitchains <pid> <folder> <mapping>: isolated, non-suspending WCT child.
// Legacy syntax remains: <pid> <output.dmp> <level 1-3>.
#include "IndependentShared.h"
#include "IndependentDecision.h"
#include "DumpValidation.h"
#include "StoragePolicy.h"
#include "ExternalWaitChains.h"
#include "HookTrace.h"
#include "CallStacks.h"
#include "Verdict.h"
#include "SessionEnd.h"
#include <DbgHelp.h>
#include <TlHelp32.h>
#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
// Bind each helper to the original target HANDLE, not a later process reusing its PID.
// Never terminate a worker while Skyrim is alive: it may briefly own a suspended thread.
class TargetLifetime {
    HANDLE process_ = nullptr, stop_ = nullptr, thread_ = nullptr;
    DWORD graceMs_ = 0;
    static DWORD WINAPI WaitForTarget(void* self) {
        auto& target = *static_cast<TargetLifetime*>(self);
        HANDLE handles[] = {target.stop_, target.process_};
        if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
            // (17) the monitor gets a moment to write LastSession.txt before this safety net ends it
            if (target.graceMs_ && WaitForSingleObject(target.stop_, target.graceMs_) == WAIT_OBJECT_0) return 0;
            TerminateProcess(GetCurrentProcess(), 11); // only this helper, and only AFTER Skyrim has exited
        }
        return 0;
    }
public:
    explicit TargetLifetime(DWORD pid, ULONGLONG expectedCreation = 0, DWORD graceMs = 0) : graceMs_(graceMs) {
        process_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process_ || WaitForSingleObject(process_, 0) != WAIT_TIMEOUT) return;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(process_, &created, &exited, &kernel, &user)) return;
        const auto creation = (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
        if (expectedCreation && creation != expectedCreation) return;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_) thread_ = CreateThread(nullptr, 0, WaitForTarget, this, 0, nullptr);
    }
    explicit operator bool() const { return thread_ != nullptr; }
    ~TargetLifetime() {
        if (stop_) SetEvent(stop_);
        if (thread_) { WaitForSingleObject(thread_, INFINITE); CloseHandle(thread_); }
        if (stop_) CloseHandle(stop_);
        if (process_) CloseHandle(process_);
    }
    TargetLifetime(const TargetLifetime&) = delete;
    TargetLifetime& operator=(const TargetLifetime&) = delete;
};
static void Log(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::app);
    out << GetTickCount64() << " ms: " << text << '\n';
    out.flush();
}
static int Dump(DWORD pid, const fs::path& output, int level, const fs::path& log) {
    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, pid);
    if (!process) { Log(log, "OpenProcess failed: " + std::to_string(GetLastError())); return 3; }
    const auto partial = fs::path(output.wstring() + L".partial");
    HANDLE file = CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        Log(log, "CreateFile failed: " + std::to_string(GetLastError())); CloseHandle(process); return 4;
    }
    DWORD type = MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules;
    if (level >= 2) type |= MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithHandleData | MiniDumpWithProcessThreadData;
    if (level >= 3) type |= MiniDumpWithFullMemory | MiniDumpWithFullMemoryInfo;
    Log(log, "dump started, level " + std::to_string(level));
    BOOL ok = MiniDumpWriteDump(process, pid, file, static_cast<MINIDUMP_TYPE>(type), nullptr, nullptr, nullptr);
    DWORD error = ok ? 0 : GetLastError();
    if (!FlushFileBuffers(file) && ok) { ok = FALSE; error = GetLastError(); }
    CloseHandle(file); CloseHandle(process);
    std::string validationError;
    if (ok && !DumpValidation::Validate(partial, validationError)) {
        ok = FALSE;
        Log(log, "dump validation FAILED: " + validationError);
    }
    if (ok && !MoveFileExW(partial.c_str(), output.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ok = FALSE; error = GetLastError();
    }
    if (!ok) {
        const bool removed = DeleteFileW(partial.c_str()) != FALSE;
        Log(log, "dump FAILED: " + std::to_string(error) + "; incomplete file " + (removed ? "removed" : "could not be removed"));
        return 5;
    }
    Log(log, "dump completed; header, streams and payload bounds validated");
    return 0;
}
// Minimal instruction pointers are still available when minidumps are disabled.
// Suspend only long enough to read a context; resume BEFORE formatting or logging.
static void ThreadPointers(DWORD pid, const fs::path& log) {
    std::ofstream out(log.parent_path() / L"thread_snapshot.txt");
    out << "Version 13 external thread snapshot. Stack values are candidates, NOT an unwound call stack.\n";
    HANDLE modules = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (modules != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W m{}; m.dwSize = sizeof(m);
        if (Module32FirstW(modules, &m)) do {
            out << "MODULE base=0x" << std::hex << reinterpret_cast<std::uintptr_t>(m.modBaseAddr)
                << " size=0x" << m.modBaseSize << std::dec << " " << fs::path(m.szExePath).string() << '\n';
        } while (Module32NextW(modules, &m));
        CloseHandle(modules);
    }
    HANDLE process = OpenProcess(PROCESS_VM_READ, FALSE, pid);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        Log(log, "thread snapshot failed");
        if (process) CloseHandle(process);
        return;
    }
    THREADENTRY32 te{}; te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
        if (!thread) { out << "THREAD " << te.th32ThreadID << " open failed\n"; continue; }
        CONTEXT context{}; context.ContextFlags = CONTEXT_CONTROL;
        std::uint64_t stack[64]{};
        SIZE_T bytes = 0;
        bool ok = false;
        DWORD resumeError = 0;
        if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
            ok = GetThreadContext(thread, &context) != FALSE;
            if (ok && process) ReadProcessMemory(process, reinterpret_cast<LPCVOID>(context.Rsp), stack, sizeof(stack), &bytes);
            if (ResumeThread(thread) == static_cast<DWORD>(-1)) resumeError = GetLastError();
        }
        CloseHandle(thread);
        // All formatting, allocations and disk writes happen AFTER resuming the target.
        out << "THREAD " << te.th32ThreadID;
        if (ok) {
            out << " RIP=0x" << std::hex << context.Rip << " RSP=0x" << context.Rsp << std::dec << '\n';
            out << "RAW STACK VALUES";
            for (SIZE_T i = 0; i < bytes / sizeof(stack[0]); ++i) out << " 0x" << std::hex << stack[i];
            out << std::dec << '\n';
        } else out << " context unavailable\n";
        if (resumeError) out << "WARNING resume failed: " << resumeError << '\n';
    } while (Thread32Next(snap, &te));
    out.flush();
    CloseHandle(snap);
    if (process) CloseHandle(process);
    Log(log, "external thread/module snapshot saved");
}
static bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
// A disposable process contains blocking WCT calls. Unlike the capture worker,
// this process never suspends target threads and can safely be stopped on timeout.
static void WaitChainsBounded(DWORD pid, const fs::path& folder, const wchar_t* mappingName) {
    const auto log = folder / L"capture.log";
    wchar_t exe[32768]{};
    if (!GetModuleFileNameW(nullptr, exe, 32768)) { Log(log, "wait chains FAILED: helper path unavailable"); return; }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        if (job) CloseHandle(job);
        Log(log, "wait chains SKIPPED: unable to establish child-process cleanup"); return;
    }
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --waitchains " + std::to_wstring(pid) +
        L" \"" + folder.wstring() + L"\" \"" + mappingName + L"\"";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
        nullptr, nullptr, &si, &pi)) {
        Log(log, "wait chains FAILED: process launch error " + std::to_string(GetLastError()));
        CloseHandle(job); return;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        Log(log, "wait chains FAILED: child setup error " + std::to_string(GetLastError()));
        TerminateProcess(pi.hProcess, 12); // Only our new, non-capturing child.
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess); CloseHandle(job); return;
    }
    CloseHandle(pi.hThread);
    const DWORD wait = WaitForSingleObject(pi.hProcess, 5000);
    if (wait == WAIT_OBJECT_0) {
        DWORD code = 1;
        if (!GetExitCodeProcess(pi.hProcess, &code)) code = 1;
        Log(log, "wait chains child finished, exit code " + std::to_string(code));
    } else {
        Log(log, wait == WAIT_TIMEOUT ? "wait chains PARTIAL: five-second deadline exceeded" : "wait chains FAILED: child wait error");
        // Job close kills this child only, including if the parent exits unexpectedly.
    }
    CloseHandle(job);
    CloseHandle(pi.hProcess);
}
static void Prune(const fs::path& root, const std::wstring& prefix, DWORD keep) {
    std::error_code ec;
    std::vector<fs::path> paths;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_directory(ec) && it->path().filename().wstring().rfind(prefix, 0) == 0) paths.push_back(it->path());
    std::sort(paths.begin(), paths.end());
    // Folder names begin with a fixed-width wall-clock timestamp.
    // (17) The newest report of each kind of freeze (its signature) is kept; older ones go first.
    std::map<std::string, std::size_t> newest;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto sig = Verdict::SignatureOf(paths[i]);
        if (!sig.empty()) newest[sig] = i;
    }
    std::vector<bool> keepIt(paths.size(), false);
    for (const auto& [sig, i] : newest) keepIt[i] = true;
    std::size_t count = paths.size();
    const std::size_t limit = std::max<DWORD>(keep, 1);
    for (std::size_t i = 0; i < paths.size() && count >= limit; ++i) {
        if (keepIt[i] && count < limit + 30) continue;  // protected, unless there are far too many kinds
        fs::remove_all(paths[i], ec);
        --count;
    }
}
static void PruneMonitorLogs(const fs::path& root) {
    std::error_code ec;
    std::vector<fs::path> logs;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (it->is_regular_file(ec) && name.rfind(L"independent_", 0) == 0 && it->path().extension() == L".log")
            logs.push_back(it->path());
    }
    std::sort(logs.begin(), logs.end());
    while (logs.size() >= 20) { fs::remove(logs.front(), ec); logs.erase(logs.begin()); }
}
static std::wstring Stamp() {
    SYSTEMTIME t{}; GetLocalTime(&t);
    wchar_t s[64]{};
    swprintf_s(s, L"%04u%02u%02u_%02u%02u%02u_%03u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return s;
}
static int Watch(DWORD pid, const wchar_t* mappingName, const fs::path& root) {
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return 3;
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mappingName);
    if (!mapping) { CloseHandle(process); return 6; }
    auto p = static_cast<IndependentShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(IndependentShared)));
    if (!p || p->version != kIndependentProtocol || p->pid != pid) {
        if (p) UnmapViewOfFile(p); CloseHandle(mapping); CloseHandle(process); return 7;
    }
    TargetLifetime lifetime(pid, p->targetCreationTime, 20000);
    if (!lifetime) { UnmapViewOfFile(p); CloseHandle(mapping); CloseHandle(process); return 11; }
    std::error_code ec;
    fs::create_directories(root, ec);
    PruneMonitorLogs(root);
    const auto log = root / (L"independent_" + Stamp() + L".log");
    Log(log, "version 17 independent watchdog ready (protocol 14); manual capture available during startup; focus never suppresses capture; target pid " + std::to_string(pid));
    // (17) session watch: RAM paging, modules (for naming survived errors, Open Papyrus), Open Papyrus early catch
    SessionEnd::Paging paging;
    SessionEnd::Facts facts;
    facts.started = SessionEnd::Stamp();
    const auto sessionStart = fs::file_time_type::clock::now();
    std::vector<SessionEnd::ModuleRange> mods = SessionEnd::Modules(pid);
    bool openPapyrus = SessionEnd::HasOpenPapyrus(mods);
    if (openPapyrus) Log(log, "Open Papyrus detected (OpenPapyrus.dll): treated as the script engine; its 5-second worker stop is caught at about 2.5 seconds");
    if (!paging.Available()) Log(log, "RAM paging check unavailable (performance counter \\Memory\\Pages Input/sec could not be opened)");
    ULONGLONG lastSample = 0, lastModules = GetTickCount64(), loadBegan = 0, loadPagingMs = 0;
    bool pagingWas = false, wasLoading = false, opChecked = false, opTrigger = false, workerOp = false;
    fs::path currentFolder;
    wchar_t exe[32768]{}; GetModuleFileNameW(nullptr, exe, 32768);
    HANDLE worker = nullptr;
    bool workerManual = false;
    DWORD autoCount = 0, sequence = 0;
    ULONGLONG lastManual = 0, workerStart = 0, lastRetention = 0;
    bool slowWorkerLogged = false;
    bool incompleteCleaned = false;
    IndependentDecision::Episode episode;
    IndependentDecision::KeyHold key;
    IndependentDecision::ManualRequest manualRequest;
    while (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        const auto now = GetTickCount64();
        InterlockedExchange64(&p->helperTick, static_cast<LONG64>(now));
        if (worker && WaitForSingleObject(worker, 0) == WAIT_OBJECT_0) {
            DWORD code = 0; GetExitCodeProcess(worker, &code);
            Log(log, "capture worker exited: " + std::to_string(code));
            CloseHandle(worker); worker = nullptr;
            // (17) remember what the capture said, for LastSession.txt
            {
                std::ifstream vf(currentFolder / L"verdict.txt");
                std::string line;
                while (std::getline(vf, line))
                    if (line.rfind("VERDICT: ", 0) == 0) { facts.lastVerdict = line.substr(9); break; }
                facts.lastCapture = CallStacks::Narrow(currentFolder.filename().wstring());
            }
            if (workerOp) { InterlockedExchange(&p->openPapyrusStop, 0); workerOp = false; }
            // The worker normally releases its lease on exit. This also handles
            // a worker that failed before opening the mapping or crashed.
            if (ReadFlag(&p->captureOwner) == 2) {
                InterlockedExchange64(&p->captureEndTick, static_cast<LONG64>(now));
                InterlockedCompareExchange(&p->captureOwner, 0, 2);
            }
            if (workerManual) InterlockedIncrement(&p->manualCompleted);
            else InterlockedIncrement(&p->automaticCompleted);
        }
        if (worker && now - workerStart >= 180000 && !slowWorkerLogged) {
            slowWorkerLogged = true;
            Log(log, "capture worker has not finished after 180 seconds; monitor remains responsive, duplicate dump suppressed");
        }
        const bool modifiers = (!(p->modifiers & 1) || Down(VK_SHIFT)) &&
            (!(p->modifiers & 2) || Down(VK_CONTROL)) && (!(p->modifiers & 4) || Down(VK_MENU));
        const bool pressed = p->key && key.Poll(Down(static_cast<int>(p->key)), modifiers, now, p->holdMs);
        if (manualRequest.Expire(now)) Log(log, "pending manual capture SKIPPED: capture gate remained busy for 180 seconds");
        if (pressed && (!lastManual || now - lastManual >= 3000)) {
            lastManual = now;
            if (manualRequest.Queue(now)) Log(log, "manual capture queued (window focus ignored); waiting for capture gate if busy");
            else Log(log, "manual capture already pending; duplicate request coalesced");
        }
        const bool manual = manualRequest.pending;
        // Read the readiness gate BEFORE its clocks. GameReady clears startup
        // clocks before publishing this flag, so a racing poll cannot combine
        // an old startup heartbeat with the newly enabled automatic gate.
        const bool gameReady = ReadFlag(&p->gameReady) != 0;
        const bool loading = ReadFlag(&p->loading) != 0;
        // (12) While the plugin reports a shader compile on the main thread, that counts as a heartbeat
        const auto heartbeat = loading ? static_cast<ULONGLONG>(ReadTick(&p->progressTick)) :
                                         (std::max)(static_cast<ULONGLONG>(ReadTick(&p->frameTick)), static_cast<ULONGLONG>(ReadTick(&p->shaderTick)));
        const auto owner = ReadFlag(&p->captureOwner);
        const bool automatic = episode.ObserveState(now, heartbeat, loading ? p->loadMs : p->frameMs,
            worker != nullptr || owner == 1 || owner == 2,
            static_cast<ULONGLONG>(ReadTick(&p->captureEndTick)), loading, p->captureLoading != 0, gameReady) && autoCount < p->maxCaptures;
        // ---- (17) once a second: RAM paging, slow loads, module list
        if (now - lastSample >= 1000) {
            const auto dt = lastSample ? now - lastSample : 0;
            lastSample = now;
            const bool pg = paging.Sample(now);
            InterlockedExchange(&p->pagingActive, pg ? 1 : 0);
            if (pg && !pagingWas) Log(log, "WARNING: RAM " + std::to_string(paging.Load()) + "% full and Windows is paging hard (" +
                                           std::to_string(static_cast<int>(paging.PagesIn())) + " pages/s read from disk) for 15+ seconds: everything slows down");
            if (!pg && pagingWas) Log(log, "RAM paging back to normal (RAM " + std::to_string(paging.Load()) + "%)");
            pagingWas = pg;
            if (loading && !wasLoading) { loadBegan = now; loadPagingMs = 0; }
            if (loading && (pg || (paging.Load() >= 85 && paging.PagesIn() >= 1000.0))) loadPagingMs += dt;
            if (!loading && wasLoading && loadBegan) {
                const auto len = now - loadBegan;
                if (len >= 20000 && loadPagingMs * 2 >= len) {
                    const auto text = std::to_string(len / 1000) + " s, RAM full and paging for " + std::to_string(loadPagingMs / 1000) + " s of it (" + SessionEnd::Stamp() + ")";
                    Log(log, "slow loading screen caused by paging: " + text);
                    if (facts.slowLoads.size() < 20) facts.slowLoads.push_back(text);
                }
            }
            wasLoading = loading;
            if (now - lastModules >= 5000 && !worker) {
                lastModules = now;
                mods = SessionEnd::Modules(pid);
                if (!openPapyrus && SessionEnd::HasOpenPapyrus(mods)) {
                    openPapyrus = true;
                    Log(log, "Open Papyrus detected (OpenPapyrus.dll)");
                }
            }
        }
        // ---- (17) Open Papyrus early catch: the game stopped answering and the main thread waits inside OpenPapyrus.dll
        {
            const auto any = (std::max)({ static_cast<ULONGLONG>(ReadTick(&p->frameTick)), static_cast<ULONGLONG>(ReadTick(&p->progressTick)),
                static_cast<ULONGLONG>(ReadTick(&p->shaderTick)) });
            if (any && now >= any && now - any < 500) opChecked = false;
            if (openPapyrus && gameReady && !opChecked && !worker && owner == 0 && any && now >= any && now - any >= 2500) {
                opChecked = true;
                if (SessionEnd::MainWaitsInOpenPapyrus(pid, static_cast<DWORD>(ReadFlag(&p->mainThreadId)))) {
                    opTrigger = true;
                    ++facts.openPapyrusCatches;
                    InterlockedExchange(&p->openPapyrusStop, 1);
                    Log(log, "Open Papyrus stop caught: no frame for " + std::to_string(now - any) + " ms and the main thread waits inside OpenPapyrus.dll (it closes the game after 5 s); capturing now");
                }
            }
        }
        if (manual || automatic || opTrigger) {
            if (worker) {
                // Retain a manual request until the current worker finishes.
            } else if (InterlockedCompareExchange(&p->captureOwner, 2, 0) != 0) {
                // Retry the pending request on the next monitor tick.
            } else {
                if (manual) manualRequest.Started();
                // Consume this episode before starting any work. Transient progress
                // during a capture cannot cause an immediate second automatic capture.
                episode.Captured();
                try {
                const bool op = opTrigger && !manual;
                opTrigger = false;
                const std::wstring prefix = manual ? L"independent_manual_" : L"independent_emergency_";
                Prune(root, prefix, manual ? p->keepManual : p->keepEmergency);
                const auto folder = root / (prefix + Stamp() + L"_" + std::to_wstring(++sequence));
                fs::create_directories(folder, ec);
                const auto stage = folder / L"capture.log";
                currentFolder = folder;
                workerOp = op;
                Log(stage, std::string("capture requested, reason: ") + (manual ? "manual key" : op ? "Open Papyrus stop (main thread waits for a stuck script worker)" : loading ? "loading progress stopped" : "frame heartbeat stopped") +
                    ", target pid " + std::to_string(pid) + ", heartbeat age ms " + (heartbeat ? std::to_string(now - heartbeat) : "unknown"));
                const DWORD level = manual && !p->manualDump ? 0 : p->dumpLevel;
                std::wstring command = L"\"" + std::wstring(exe) + L"\" --capture " + std::to_wstring(pid) + L" \"" + folder.wstring() + L"\" " + std::to_wstring(level) + L" \"" + mappingName + L"\" " +
                                       (manual ? L"manual" : op ? L"openpapyrus" : loading ? L"loading" : L"frame");
                STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
                if (CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                    CloseHandle(pi.hThread); worker = pi.hProcess; workerManual = manual; workerStart = now; slowWorkerLogged = false;
                    Log(log, "capture worker started: " + folder.string());
                    if (!manual) { ++autoCount; ++facts.autoCaptures; }
                } else {
                    Log(stage, "capture worker launch FAILED: " + std::to_string(GetLastError()));
                    InterlockedExchange64(&p->captureEndTick, static_cast<LONG64>(now));
                    InterlockedCompareExchange(&p->captureOwner, 0, 2);
                    // One attempt per episode also bounds worker-launch failures.
                    if (!manual) ++autoCount;
                }
                } catch (...) {
                    if (!worker) {
                        InterlockedExchange64(&p->captureEndTick, static_cast<LONG64>(GetTickCount64()));
                        InterlockedCompareExchange(&p->captureOwner, 0, 2);
                    }
                    throw;
                }
            }
        }
        // Scan only outside loading and captures. Serialize against plugin reports/profiling.
        if (!loading && !worker && (!incompleteCleaned || (p->maxStorageMB && (!lastRetention || now - lastRetention >= 60000))) &&
            InterlockedCompareExchange(&p->captureOwner, 3, 0) == 0) {
            lastRetention = now;
            try {
                if (!incompleteCleaned) {
                    const auto removed = StoragePolicy::RemoveIncomplete(root);
                    if (removed) Log(log, "removed interrupted partial dumps: " + std::to_string(removed));
                    incompleteCleaned = true;
                }
                const auto result = StoragePolicy::Enforce(root, static_cast<std::uint64_t>(p->maxStorageMB) * 1024 * 1024, {log});
                if (result.removed || result.errors || result.after > static_cast<std::uint64_t>(p->maxStorageMB) * 1024 * 1024)
                    Log(log, "storage retention: removed " + std::to_string(result.removed) + ", remaining bytes " +
                        std::to_string(result.after) + "; active/recent logs protected; errors " + std::to_string(result.errors));
            } catch (...) { InterlockedCompareExchange(&p->captureOwner, 0, 3); throw; }
            InterlockedCompareExchange(&p->captureOwner, 0, 3);
        }
        Sleep(20);
    }
    Log(log, "target exited; independent monitor stopping");
    // ---- (17) how the session ended: LastSession.txt (the plugin shows a short notice on the next save load)
    try {
        DWORD exitCode = 0;
        GetExitCodeProcess(process, &exitCode);
        facts.exitCode = exitCode;
        facts.quit = ReadFlag(&p->quitSeen) != 0;
        facts.detach = ReadFlag(&p->cleanDetach) != 0;
        facts.gameReady = ReadFlag(&p->gameReady) != 0;
        facts.loading = ReadFlag(&p->loading) != 0;
        facts.deviceRemoved = ReadFlag(&p->deviceRemoved);
        const auto now = GetTickCount64();
        const auto hb = static_cast<ULONGLONG>(facts.loading ? ReadTick(&p->progressTick) : (std::max)(ReadTick(&p->frameTick), ReadTick(&p->shaderTick)));
        facts.heartbeatAgeMs = hb && now >= hb ? now - hb : 0;
        facts.pagingEpisodes = paging.Episodes();
        facts.cell.assign(p->cell, strnlen(p->cell, sizeof(p->cell)));
        std::map<std::string, std::map<DWORD, long>> byModule;
        for (const auto& e : p->survived) {
            if (!e.address || !e.count) continue;
            const auto* m = SessionEnd::FindModule(mods, static_cast<std::uintptr_t>(e.address));
            byModule[m ? m->name : std::string("run-time code (no module)")][static_cast<DWORD>(e.code)] += e.count;
        }
        for (const auto& [mod, codes] : byModule)
            for (const auto& [code, count] : codes) {
                const auto name = SessionEnd::CodeName(code);
                facts.survived.emplace_back(mod, std::to_string(count) + " x " + SessionEnd::Hex32(code) + (name.empty() ? "" : " " + name));
            }
        facts.survivedDropped = ReadFlag(&p->survivedDropped);
        facts.crashLog = SessionEnd::NewestCrashLog(root.parent_path(), sessionStart);
        SessionEnd::Write(root, facts);
        Log(log, "LastSession.txt written (exit code " + SessionEnd::Hex32(exitCode) + ")");
    } catch (const std::exception& e) { Log(log, std::string("LastSession.txt FAILED: ") + e.what()); }
    if (worker) {
        // The target has exited, so ending our own worker cannot leave a live game thread suspended.
        TerminateProcess(worker, 11);
        CloseHandle(worker);
    }
    UnmapViewOfFile(p); CloseHandle(mapping); CloseHandle(process);
    return 0;
}
// The worker releases the shared lease even if the monitor exits first.
struct WorkerLease {
    HANDLE mapping = nullptr;
    IndependentShared* p = nullptr;
    explicit WorkerLease(const wchar_t* name) {
        mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
        if (mapping) p = static_cast<IndependentShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(IndependentShared)));
    }
    ~WorkerLease() {
        if (p) {
            InterlockedExchange64(&p->captureEndTick, static_cast<LONG64>(GetTickCount64()));
            InterlockedCompareExchange(&p->captureOwner, 0, 2);
            UnmapViewOfFile(p);
        }
        if (mapping) CloseHandle(mapping);
    }
};
static int Main(int argc, wchar_t** argv) {
    if (argc == 5 && wcscmp(argv[1], L"--waitchains") == 0) {
        // Do not use WorkerLease: the parent capture worker owns the shared gate.
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, argv[4]);
        if (!mapping) return 6;
        auto p = static_cast<const IndependentShared*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(IndependentShared)));
        DWORD pid = static_cast<DWORD>(wcstoul(argv[2], nullptr, 10));
        if (!p || p->version != kIndependentProtocol || p->pid != pid || !pid) {
            if (p) UnmapViewOfFile(p);
            CloseHandle(mapping); return 6;
        }
        // Read-only mapping: volatile read, not an interlocked operation that writes.
        const DWORD mainTid = static_cast<DWORD>(p->mainThreadId);
        const ULONGLONG creation = p->targetCreationTime;
        UnmapViewOfFile(p); CloseHandle(mapping);
        TargetLifetime lifetime(pid, creation);
        if (!lifetime) return 11;
        return ExternalWaitChains::Collect(pid, mainTid, fs::path(argv[3]) / L"wait_chains.txt");
    }
    if (argc == 5 && wcscmp(argv[1], L"--watch") == 0)
        return Watch(static_cast<DWORD>(wcstoul(argv[2], nullptr, 10)), argv[3], fs::path(argv[4]));
    if ((argc == 6 || argc == 7) && wcscmp(argv[1], L"--capture") == 0) {
        WorkerLease lease(argv[5]);
        if (!lease.p || lease.p->version != kIndependentProtocol) return 6;
        DWORD pid = static_cast<DWORD>(wcstoul(argv[2], nullptr, 10));
        int level = _wtoi(argv[4]);
        if (!pid || level < 0 || level > 3) return 2;
        if (lease.p->pid != pid) return 6;
        TargetLifetime lifetime(pid, lease.p->targetCreationTime);
        if (!lifetime) return 11;
        const fs::path folder(argv[3]), log = folder / L"capture.log";
        Log(log, "capture worker started outside Skyrim");
        int result = 0;
        // Small dump FIRST, before any optional larger dump or detailed thread work.
        if (level) result = Dump(pid, folder / L"SkyrimSE.dmp", 1, log);
        // Save initial evidence before starting potentially blocking wait-chain queries.
        if (!level || result != 0) ThreadPointers(pid, log);
        // (14) Follow the main thread's code: running or waiting, code patched in memory, where its jumps lead
        HookTrace::Write(pid, static_cast<DWORD>(lease.p->mainThreadId), folder / L"hook_trace.txt", log, &Log);
        // (15) Real call stacks for every thread, unwound with the modules' unwind tables, with Address Library IDs
        // (17) with the verdict, signature, freeze history and Papyrus stacks
        Verdict::Context ctx;
        {
            auto* sp = lease.p;
            const std::wstring why = argc == 7 ? argv[6] : L"";
            ctx.manual = why == L"manual";
            ctx.openPapyrusStop = why == L"openpapyrus" || ReadFlag(&sp->openPapyrusStop) != 0;
            ctx.reason = ctx.manual ? "manual capture key" : ctx.openPapyrusStop ? "Open Papyrus stop (caught early)" : why == L"loading" ? "loading progress stopped" : "the game stopped drawing frames";
            ctx.loading = ReadFlag(&sp->loading) != 0;
            const auto save = static_cast<ULONGLONG>(ReadTick(&sp->saveTick)), frame = static_cast<ULONGLONG>(ReadTick(&sp->frameTick));
            ctx.saving = save && save >= frame && GetTickCount64() - save < 15 * 60 * 1000;
            ctx.paging = ReadFlag(&sp->pagingActive) != 0;
            ctx.deviceRemoved = ReadFlag(&sp->deviceRemoved);
            for (int tries = 0; tries < 50; ++tries) {
                const auto seq = ReadFlag(&sp->textSeq);
                if (seq & 1) { Sleep(1); continue; }
                ctx.cell.assign(sp->cell, strnlen(sp->cell, sizeof(sp->cell)));
                ctx.menus.assign(sp->menus, strnlen(sp->menus, sizeof(sp->menus)));
                if (ReadFlag(&sp->textSeq) == seq) break;
            }
            ctx.root = folder.parent_path();
            ctx.folder = folder;
        }
        CallStacks::Write(pid, static_cast<DWORD>(lease.p->mainThreadId), folder / L"call_stacks.txt", log, &Log, Verdict::Analyzer(ctx, log, &Log));
        if (lease.p->waitChains) WaitChainsBounded(pid, folder, argv[5]);
        else Log(log, "wait chains SKIPPED: bWaitChains=0");
        if (level > 1 && result == 0) result = Dump(pid, folder / L"SkyrimSE_extended.dmp", level, log);
        Log(log, "capture worker finished, result " + std::to_string(result));
        return result;
    }
    if (argc != 4) return 2;
    DWORD pid = static_cast<DWORD>(wcstoul(argv[1], nullptr, 10));
    int level = _wtoi(argv[3]);
    if (!pid || level < 1 || level > 3) return 2;
    TargetLifetime lifetime(pid);
    if (!lifetime) return 11;
    const fs::path output(argv[2]);
    return Dump(pid, output, level, fs::path(output.wstring() + L".log"));
}

int wmain(int argc, wchar_t** argv) {
    try { return Main(argc, argv); }
    catch (const std::exception& e) {
        // Leave evidence even if a filesystem conversion or allocation fails.
        try {
            fs::path folder;
            if (argc == 5 && wcscmp(argv[1], L"--watch") == 0) folder = argv[4];
            else if (argc == 5 && wcscmp(argv[1], L"--waitchains") == 0) folder = argv[3];
            else if ((argc == 6 || argc == 7) && wcscmp(argv[1], L"--capture") == 0) folder = argv[3];
            else if (argc == 4) folder = fs::path(argv[2]).parent_path();
            if (!folder.empty()) Log(folder / L"independent_error.log", e.what());
        } catch (...) {}
        return 8;
    }
}
