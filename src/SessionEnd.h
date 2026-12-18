#pragma once
// Version 17, helper side (TheWatcherDump.exe --watch): things the monitor keeps an eye on while the game runs,
// and the LastSession summary it writes when the game process ends.
//
// - RAM full and paging: system page-in rate (PDH "\Memory\Pages Input/sec") high while RAM is 85% or more full,
//   for 15 seconds in a row. Loading screens that were slow because of it are tagged too.
// - Open Papyrus early catch: Open Papyrus waits at most 5 seconds for its script workers when it stops the script
//   engine for a save, load or reset, then closes the game on purpose. When the game stops answering and the main
//   thread is waiting inside OpenPapyrus.dll, the monitor captures at about 2.5 seconds, while the stuck worker is
//   still there to be seen.
// - Session end: the game's exit code, the plugin's Quit flag and orderly-unload flag, the errors it survived
//   (handled exceptions counted by the plugin, named here by module), and what the last capture said.
#include "IndependentShared.h"
#include "CallStacks.h"
#include <Pdh.h>
#include <PdhMsg.h>
#include <ctime>

namespace SessionEnd
{
    namespace fs = std::filesystem;

    // ---------------------------------------------------------------- RAM full and paging
    class Paging
    {
    public:
        Paging()
        {
            if (PdhOpenQueryW(nullptr, 0, &query_) == ERROR_SUCCESS &&
                PdhAddEnglishCounterW(query_, L"\\Memory\\Pages Input/sec", 0, &counter_) == ERROR_SUCCESS)
                PdhCollectQueryData(query_);
            else counter_ = nullptr;
        }
        ~Paging() { if (query_) PdhCloseQuery(query_); }

        // Call about once a second. Returns true while RAM is 85%+ full and pages come in from disk at 1000+/s
        // for 15 seconds in a row.
        bool Sample(std::uint64_t now)
        {
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            load_ = ms.dwMemoryLoad;
            double pagesIn = 0;
            if (counter_ && PdhCollectQueryData(query_) == ERROR_SUCCESS) {
                PDH_FMT_COUNTERVALUE v{};
                if (PdhGetFormattedCounterValue(counter_, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS) pagesIn = v.doubleValue;
            }
            pagesIn_ = pagesIn;
            const bool hard = load_ >= 85 && pagesIn >= 1000.0;
            if (!hard) { since_ = 0; active_ = false; return false; }
            if (!since_) since_ = now;
            if (!active_ && now - since_ >= 15000) { active_ = true; ++episodes_; }
            return active_;
        }
        DWORD  Load() const { return load_; }
        double PagesIn() const { return pagesIn_; }
        int    Episodes() const { return episodes_; }
        bool   Available() const { return counter_ != nullptr; }

    private:
        PDH_HQUERY   query_ = nullptr;
        PDH_HCOUNTER counter_ = nullptr;
        std::uint64_t since_ = 0;
        bool   active_ = false;
        DWORD  load_ = 0;
        double pagesIn_ = 0;
        int    episodes_ = 0;
    };

    // ---------------------------------------------------------------- module list, kept for naming survived errors
    struct ModuleRange
    {
        std::uintptr_t base = 0, size = 0;
        std::string    name;
    };

    inline std::vector<ModuleRange> Modules(DWORD pid)
    {
        std::vector<ModuleRange> out;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap == INVALID_HANDLE_VALUE) return out;
        MODULEENTRY32W m{};
        m.dwSize = sizeof(m);
        if (Module32FirstW(snap, &m)) do {
            out.push_back({ reinterpret_cast<std::uintptr_t>(m.modBaseAddr), m.modBaseSize, CallStacks::Narrow(m.szModule) });
        } while (Module32NextW(snap, &m));
        CloseHandle(snap);
        return out;
    }

    inline const ModuleRange* FindModule(const std::vector<ModuleRange>& mods, std::uintptr_t a)
    {
        for (const auto& m : mods)
            if (a >= m.base && a < m.base + m.size) return &m;
        return nullptr;
    }

    inline bool HasOpenPapyrus(const std::vector<ModuleRange>& mods)
    {
        for (const auto& m : mods) {
            std::string n = m.name;
            std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (n == "openpapyrus.dll") return true;
        }
        return false;
    }

    // ---------------------------------------------------------------- Open Papyrus early catch
    // True when the main thread is waiting (its top frame is in Windows) with OpenPapyrus.dll on its stack:
    // Open Papyrus's stop is waiting for its workers. One short suspension of the main thread only.
    inline bool MainWaitsInOpenPapyrus(DWORD pid, DWORD mainTid)
    {
        if (!mainTid) return false;
        HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
        if (!process) return false;
        bool result = false;
        {
            const auto f = CallStacks::Freeze(process, mainTid, 64 * 1024);
            CallStacks::Target t(process, pid);
            if (f.ok) {
                const auto w = CallStacks::Unwind(t, f, 32);
                bool       op = false, waiting = false;
                for (std::size_t k = 0; k < w.frames.size(); ++k) {
                    const auto* m = t.Find(static_cast<std::uintptr_t>(w.frames[k].rip));
                    if (!m) continue;
                    std::string n = m->name;
                    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (k == 0) waiting = n == "ntdll.dll" || n == "kernelbase.dll" || n == "kernel32.dll" || n == "msvcp140.dll";
                    if (n == "openpapyrus.dll") { op = true; break; }
                }
                result = op && waiting;
            }
        }
        CloseHandle(process);
        return result;
    }

    // ---------------------------------------------------------------- the summary of how the game session ended
    inline std::string Hex32(DWORD v)
    {
        char b[16]{};
        std::snprintf(b, sizeof(b), "0x%08lX", static_cast<unsigned long>(v));
        return b;
    }

    inline std::string CodeName(DWORD c)
    {
        switch (c) {
        case 0xC0000005: return "access violation (read or write of bad memory)";
        case 0xC00000FD: return "stack overflow (endless recursion)";
        case 0xC0000409: return "fail-fast / stack buffer overrun: the program stopped itself on purpose (abort, a fatal check)";
        case 0xC0000374: return "heap corruption";
        case 0xC0000017: return "out of memory";
        case 0xC000001D: return "illegal instruction";
        case 0xC0000094: return "integer division by zero";
        case 0xC0000096: return "privileged instruction";
        case 0xC0000602: return "fail-fast exception";
        case 0xE06D7363: return "C++ exception";
        case 0x80000003: return "breakpoint";
        case 0x80000004: return "single step";
        case 0xC0000008: return "invalid handle";
        case 0xC000008E: case 0xC000008F: case 0xC0000090: case 0xC0000091: case 0xC0000092: case 0xC0000093: return "floating-point error";
        default: return {};
        }
    }

    inline std::string Stamp()
    {
        const auto t = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &t);
        char b[32]{};
        std::strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tm);
        return b;
    }

    struct Facts
    {
        DWORD         exitCode = 0;
        bool          quit = false, detach = false, gameReady = false;
        long          deviceRemoved = 0;
        std::uint64_t heartbeatAgeMs = 0;  // how long the game had not drawn a frame when it ended
        bool          loading = false;
        std::string   started, cell, lastVerdict, lastCapture;
        int           autoCaptures = 0, pagingEpisodes = 0, openPapyrusCatches = 0;
        std::vector<std::string> slowLoads;
        std::vector<std::pair<std::string, std::string>> survived;  // module, "N x code (name)"
        long          survivedDropped = 0;
        fs::path      crashLog;
    };

    // newest crash log (CrashLogger, Trainwreck, .NET Script Framework) written after the session started
    inline fs::path NewestCrashLog(const fs::path& skseFolder, const fs::file_time_type& after)
    {
        std::error_code ec;
        fs::path        best;
        fs::file_time_type bestTime{};
        for (fs::directory_iterator it(skseFolder, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            std::string n = CallStacks::Narrow(it->path().filename().wstring());
            std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (n.find("crash") == std::string::npos) continue;
            const auto t = it->last_write_time(ec);
            if (ec || t < after) continue;
            if (best.empty() || t > bestTime) { best = it->path(); bestTime = t; }
        }
        return best;
    }

    inline void Write(const fs::path& root, const Facts& f)
    {
        std::string how, cause, notice;
        const bool clean = (f.quit || f.detach) && f.exitCode == 0;
        const auto name = CodeName(f.exitCode);
        if (clean) {
            how = "ended cleanly (the game's Quit was chosen" + std::string(f.detach ? ", orderly shutdown" : "") + ")";
        } else if (f.quit) {
            how = "the game's Quit was chosen, then the game ended with code " + Hex32(f.exitCode) + (name.empty() ? "" : " - " + name);
            cause = "A crash while quitting: harmless for your save, but a mod's shutdown code fails (see the crash log, if one was written).";
        } else if (f.exitCode >= 0xC0000000 || f.exitCode == 0xE06D7363 || f.exitCode == 0x80000003) {
            how = "CRASHED: " + Hex32(f.exitCode) + (name.empty() ? "" : " - " + name);
            if (f.exitCode == 0xC0000409 || f.exitCode == 0xC0000602)
                cause = "The game or a mod stopped the game on purpose after a fatal check (abort / report_and_fail)." +
                        std::string(f.openPapyrusCatches ? " Open Papyrus closes the game this way when a script worker stays stuck; The Watcher caught that this session." : "");
            else if (f.exitCode == 0xC00000FD) cause = "Endless recursion: usually two mods calling each other, or a script calling itself.";
            else if (f.exitCode == 0xC0000017) cause = "The game ran out of memory.";
            else cause = "A crash. The crash log (CrashLogger / Trainwreck) names the module and the call stack.";
            notice = "the last session CRASHED (" + Hex32(f.exitCode) + "). See LastSession.txt";
        } else if (f.gameReady && f.heartbeatAgeMs >= 8000 && !f.loading) {
            how = "FROZE (no frame for " + std::to_string(f.heartbeatAgeMs / 1000) + " s), then was closed (exit code " + Hex32(f.exitCode) + ")";
            cause = f.lastVerdict.empty() ? "A freeze; no capture was made." : "The Watcher's capture said: " + f.lastVerdict;
            notice = "the last session FROZE and was closed. See LastSession.txt";
        } else if (f.gameReady && f.loading && f.heartbeatAgeMs >= 30000) {
            how = "stuck on a loading screen (" + std::to_string(f.heartbeatAgeMs / 1000) + " s without progress), then was closed (exit code " + Hex32(f.exitCode) + ")";
            cause = f.lastVerdict.empty() ? "An infinite loading screen." : "The Watcher's capture said: " + f.lastVerdict;
            notice = "the last session was stuck on a loading screen. See LastSession.txt";
        } else if (f.exitCode == 0) {
            how = "closed without the game's own Quit (window closed, Alt+F4, or a mod or tool ended it)";
        } else {
            how = "ended with exit code " + Hex32(f.exitCode) + " without the game's own Quit (closed from outside: Task Manager, a launcher, or a crash handler)";
            notice = "the last session ended without Quit (code " + Hex32(f.exitCode) + "). See LastSession.txt";
        }
        if (f.deviceRemoved && notice.empty()) notice = "the graphics driver reset during the last session. See LastSession.txt";

        std::ostringstream o;
        const auto id = Stamp();
        o << "SESSION ID: " << id << "\n";
        if (!notice.empty()) o << "NOTICE: " << notice << "\n";
        o << "\nThe Watcher - how the last game session ended\n"
          << "==============================================\n"
          << "Started: " << f.started << "   Ended: " << id << "\n"
          << "How it ended: " << how << "\n";
        if (!cause.empty()) o << "Likely cause: " << cause << "\n";
        if (!f.crashLog.empty()) o << "Crash log: " << CallStacks::Narrow(f.crashLog.wstring()) << "\n";
        if (!f.cell.empty()) o << "Last place: " << f.cell << "\n";
        if (!f.lastCapture.empty()) o << "Last freeze capture: " << f.lastCapture << (f.lastVerdict.empty() ? "" : " - " + f.lastVerdict) << "\n";
        if (f.deviceRemoved) o << "GPU: the graphics device was LOST during the session (GetDeviceRemovedReason " << Hex32(static_cast<DWORD>(f.deviceRemoved)) << ")\n";
        if (f.pagingEpisodes) o << "RAM: " << f.pagingEpisodes << " time(s) RAM was 85%+ full and Windows paged hard for 15+ seconds\n";
        for (const auto& s : f.slowLoads) o << "Slow loading screen: " << s << "\n";
        if (f.openPapyrusCatches) o << "Open Papyrus: its script-worker stop was caught " << f.openPapyrusCatches << " time(s) (see the capture folders)\n";
        o << "\nErrors the game kept running through (handled errors, counted while it ran), by module:\n";
        if (f.survived.empty()) o << "  none\n";
        std::string lastMod;
        for (const auto& [mod, line] : f.survived) {
            if (mod != lastMod) { o << "  " << mod << "\n"; lastMod = mod; }
            o << "    " << line << "\n";
        }
        if (f.survivedDropped) o << "  (" << f.survivedDropped << " more, not recorded: the table was full)\n";
        o << "\nMany of these are normal (C++ exceptions a mod throws and catches itself). Large counts of access\n"
          << "violations in one mod mean that mod keeps reading bad memory and is a good suspect for crashes.\n";

        std::error_code ec;
        fs::create_directories(root, ec);
        {
            std::ofstream out(root / L"LastSession.txt", std::ios::trunc);
            out << o.str();
        }
        std::ofstream hist(root / L"SessionHistory.txt", std::ios::app);
        hist << id << "  " << how << (f.cell.empty() ? "" : "  |  " + f.cell) << "\n";
    }
}
