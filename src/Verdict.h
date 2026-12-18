#pragma once
// Version 17: the plain-English part of a hang report, written by the capture worker (TheWatcherDump.exe).
//
// - VERDICT: what kind of freeze this is, what that usually means and what to try, with the evidence it rests on.
// - SIGNATURE: one line naming this freeze (its kind and the first game / mod functions on the stuck thread),
//   so the same freeze can be recognized across sessions in FreezeHistory.txt.
// - PAPYRUS: the Papyrus scripts on each thread that runs one, innermost first, like a Papyrus stack dump.
// - Open Papyrus (OpenPapyrus.dll) is treated as the script engine, never as a suspect mod; its worker threads are labeled.
//
// Everything here only reads the game's memory (ReadProcessMemory) from the copies CallStacks made, plus a short
// CPU-time sample of the stuck thread. Nothing in the game is changed or suspended here.
#include "CallStacks.h"
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace Verdict
{
    namespace fs = std::filesystem;
    using namespace CallStacks;

    // Facts the monitor knows about the moment of the capture (from the shared mapping).
    struct Context
    {
        std::string reason;          // "frame heartbeat stopped", "manual key", "Open Papyrus stop", ...
        bool        manual = false;
        bool        loading = false;
        bool        saving = false;  // a save was started and no frame has run since
        bool        openPapyrusStop = false;
        bool        paging = false;  // RAM 85%+ and paging hard
        long        deviceRemoved = 0;
        std::string cell;
        std::string menus;
        fs::path    root;            // the Watchdog folder (FreezeHistory.txt lives there)
        fs::path    folder;          // this capture's folder
    };

    inline std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    // ---------------------------------------------------------------- modules
    enum class Kind { kGame, kSystem, kGraphics, kAudio, kScriptEngine, kExtender, kMod, kUnknown };

    inline bool StartsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

    inline Kind KindOf(const Module* m)
    {
        if (!m) return Kind::kUnknown;
        const auto n = Lower(m->name);
        const auto path = Lower(Narrow(m->path));
        if (n == "skyrimse.exe" || n == "skyrimvr.exe") return Kind::kGame;
        if (n == "openpapyrus.dll") return Kind::kScriptEngine;
        if (StartsWith(n, "skse64_") || StartsWith(n, "sksevr_")) return Kind::kExtender;
        const bool windowsDir = path.find("\\windows\\") != std::string::npos;
        if (StartsWith(n, "xaudio2") || n == "dsound.dll" || n == "audioses.dll" || n == "mmdevapi.dll" || StartsWith(n, "fmod") || n == "audiokse.dll")
            return Kind::kAudio;
        if (n == "d3d11.dll" || n == "dxgi.dll" || n == "d3d12.dll" || n == "d3d12core.dll" || n == "dxcore.dll" || StartsWith(n, "nvwgf2") ||
            StartsWith(n, "nvldumd") || StartsWith(n, "nvgpucomp") || StartsWith(n, "amdxx") || StartsWith(n, "atidxx") || StartsWith(n, "amdxc") ||
            StartsWith(n, "igd10") || StartsWith(n, "igd11") || StartsWith(n, "igdumd") || StartsWith(n, "igc64") || n == "d3d11on12.dll" ||
            path.find("\\driverstore\\") != std::string::npos)
            return Kind::kGraphics;
        if (windowsDir) return Kind::kSystem;
        return Kind::kMod;  // includes ENB/ReShade wrappers in the game folder (named as such below)
    }

    inline std::string ModLabel(const Module* m)
    {
        const auto n = Lower(m->name);
        const auto path = Lower(Narrow(m->path));
        if ((n == "d3d11.dll" || n == "dxgi.dll" || n == "d3d9.dll") && path.find("\\windows\\") == std::string::npos)
            return m->name + " (ENB or ReShade, in the game folder)";
        return m->name;
    }

    // ---------------------------------------------------------------- exports of a module, read from the game's memory
    class Exports
    {
    public:
        // name of the exported function at or just before rva (within 4 KB), "" when none
        std::string Near(const Target& t, const Module& m, std::uint32_t rva)
        {
            auto& list = Load(t, m);
            auto  it = std::upper_bound(list.begin(), list.end(), std::make_pair(rva, std::string("\xff")));
            if (it == list.begin()) return {};
            --it;
            return rva - it->first <= 0x1000 ? it->second : std::string{};
        }

    private:
        const std::vector<std::pair<std::uint32_t, std::string>>& Load(const Target& t, const Module& m)
        {
            auto [it, fresh] = cache_.try_emplace(m.base);
            if (!fresh) return it->second;
            auto&              list = it->second;
            IMAGE_DOS_HEADER   dos{};
            IMAGE_NT_HEADERS64 nt{};
            if (!t.Read(m.base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) return list;
            if (!t.Read(m.base + static_cast<std::uintptr_t>(dos.e_lfanew), &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE) return list;
            const auto& d = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
            if (!d.VirtualAddress || d.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return list;
            IMAGE_EXPORT_DIRECTORY ed{};
            if (!t.Read(m.base + d.VirtualAddress, &ed, sizeof(ed)) || ed.NumberOfNames > 65536 || ed.NumberOfFunctions > 65536) return list;
            std::vector<std::uint32_t> names(ed.NumberOfNames), funcs(ed.NumberOfFunctions);
            std::vector<std::uint16_t> ords(ed.NumberOfNames);
            if (!names.empty() && (!t.Read(m.base + ed.AddressOfNames, names.data(), names.size() * 4) ||
                                      !t.Read(m.base + ed.AddressOfNameOrdinals, ords.data(), ords.size() * 2)))
                return list;
            if (!funcs.empty() && !t.Read(m.base + ed.AddressOfFunctions, funcs.data(), funcs.size() * 4)) return list;
            for (std::size_t i = 0; i < names.size(); ++i) {
                if (ords[i] >= funcs.size()) continue;
                const auto f = funcs[ords[i]];
                if (f >= d.VirtualAddress && f < d.VirtualAddress + d.Size) continue;  // forwarder
                char buf[96]{};
                if (!t.Read(m.base + names[i], buf, sizeof(buf) - 1)) continue;
                list.emplace_back(f, std::string(buf));
            }
            std::sort(list.begin(), list.end());
            return list;
        }
        std::map<std::uintptr_t, std::vector<std::pair<std::uint32_t, std::string>>> cache_;
    };

    // ---------------------------------------------------------------- C++ objects a thread is working on
    struct Found
    {
        std::size_t   depth = 0;  // bytes from the top of the stack (registers count as 0)
        std::uint64_t ptr = 0;
        std::string   cls;
    };

    class ObjectScan
    {
    public:
        explicit ObjectScan(const Target& t) : t_(t) {}

        // C++ objects (with RTTI) pointed to from the thread's registers and the top a_bytes of its copied stack,
        // nearest first, each object once
        std::vector<Found> Scan(const Frozen& f, std::size_t a_bytes)
        {
            std::vector<Found> out;
            std::set<std::uint64_t> seen;
            auto consider = [&](std::uint64_t v, std::size_t depth) {
                if (v < 0x10000 || v > 0x7FFFFFFFFFFFull || (v & 7) || seen.count(v)) return;
                if (v >= f.stackBase && v < f.stackBase + f.stack.size()) return;  // the stack itself
                if (t_.Find(static_cast<std::uintptr_t>(v))) return;                // code / static data
                seen.insert(v);
                const auto cls = Class(v);
                if (!cls.empty()) out.push_back({ depth, v, cls });
            };
            for (const auto r : f.regs) consider(r, 0);
            const auto n = (std::min)(a_bytes, f.stack.size()) / 8;
            for (std::size_t i = 0; i < n; ++i) {
                std::uint64_t v = 0;
                std::memcpy(&v, f.stack.data() + i * 8, 8);
                consider(v, i * 8);
            }
            return out;
        }

        std::string Class(std::uint64_t p)
        {
            auto it = classes_.find(p);
            if (it != classes_.end()) return it->second;
            return classes_[p] = ClassName(t_, p);
        }

    private:
        const Target&                          t_;
        std::map<std::uint64_t, std::string>   classes_;
    };

    // ---------------------------------------------------------------- Papyrus stacks
    // A thread that runs Papyrus code works on a CodeTasklet (RTTI "CodeTasklet@Internal@BSScript", also Open
    // Papyrus's own). Its stack frames (BSScript::StackFrame: parent +00, previousFrame +08, owningFunction +10)
    // lead to the function objects, whose name / script / state are BSFixedStrings at +10 / +18 / +20 for both
    // compiled script functions and native functions.
    struct PapyrusFrame
    {
        std::string script, function, state;
        bool        native = false;
    };

    inline std::string ReadCString(const Target& t, std::uint64_t p)
    {
        if (!p) return {};
        char buf[160]{};
        if (!t.Read(static_cast<std::uintptr_t>(p), buf, sizeof(buf) - 1)) {
            // near the end of a page: read less
            for (std::size_t n = 64; n >= 8; n /= 2) {
                std::memset(buf, 0, sizeof(buf));
                if (t.Read(static_cast<std::uintptr_t>(p), buf, n)) break;
            }
        }
        std::string s(buf);
        for (auto& c : s)
            if (static_cast<unsigned char>(c) < 0x20) c = '?';
        return s;
    }

    inline std::vector<std::vector<PapyrusFrame>> PapyrusStacks(const Target& t, ObjectScan& scan, const std::vector<Found>& objs)
    {
        std::vector<std::vector<PapyrusFrame>> out;
        std::set<std::uint64_t> stacksSeen;
        for (const auto& o : objs) {
            if (!StartsWith(o.cls, "CodeTasklet@")) continue;
            std::uint64_t stack = 0, top = 0;
            if (!t.Read(static_cast<std::uintptr_t>(o.ptr + 0x10), &stack, 8) || !t.Read(static_cast<std::uintptr_t>(o.ptr + 0x30), &top, 8)) continue;
            if (!stack || !top || stacksSeen.count(stack)) continue;
            stacksSeen.insert(stack);
            std::vector<PapyrusFrame> frames;
            std::set<std::uint64_t>   visited;
            for (std::uint64_t fr = top; fr && frames.size() < 64 && !visited.count(fr); ) {
                visited.insert(fr);
                std::uint64_t data[3]{};  // parent, previousFrame, owningFunction
                if (!t.Read(static_cast<std::uintptr_t>(fr), data, sizeof(data))) break;
                if (data[0] != stack) break;  // not a frame of this stack
                PapyrusFrame pf;
                if (data[2]) {
                    std::uint64_t strs[3]{};
                    if (t.Read(static_cast<std::uintptr_t>(data[2] + 0x10), strs, sizeof(strs))) {
                        pf.function = ReadCString(t, strs[0]);
                        pf.script = ReadCString(t, strs[1]);
                        pf.state = ReadCString(t, strs[2]);
                    }
                    pf.native = Lower(scan.Class(data[2])).find("native") != std::string::npos;
                }
                frames.push_back(std::move(pf));
                fr = data[1];
            }
            if (!frames.empty()) out.push_back(std::move(frames));
        }
        return out;
    }

    inline std::string PapyrusText(const std::vector<std::vector<PapyrusFrame>>& stacks)
    {
        std::string s;
        for (const auto& st : stacks) {
            s += "  Papyrus stack (innermost first):\n";
            for (const auto& f : st) {
                s += "    [" + (f.script.empty() ? std::string("?") : f.script) + "]." + (f.function.empty() ? std::string("?") : f.function) + "()";
                if (!f.state.empty()) s += "  state \"" + f.state + "\"";
                s += f.native ? "  - native (SKSE or game code)" : "  - script";
                s += "\n";
            }
        }
        return s;
    }

    // ---------------------------------------------------------------- NPCs on the stuck thread
    inline std::string ActorText(const Target& t, std::uint64_t p, const std::string& cls)
    {
        std::uint32_t id = 0;
        std::uint64_t base = 0;
        if (!t.Read(static_cast<std::uintptr_t>(p + 0x14), &id, 4) || !id) return {};
        std::string name;
        if (cls == "PlayerCharacter") name = "the player";
        else if (t.Read(static_cast<std::uintptr_t>(p + 0x40), &base, 8) && base) {
            std::uint64_t full = 0;  // TESNPC: TESFullName at +D8, its BSFixedString at +08
            if (t.Read(static_cast<std::uintptr_t>(base + 0xE0), &full, 8)) name = ReadCString(t, full);
        }
        return (name.empty() ? std::string("NPC") : "'" + name + "'") + " " + FormHex(id);
    }

    // ---------------------------------------------------------------- the verdict
    struct Result
    {
        std::string key;      // short kind name used in the signature
        std::string title;    // "NPC pathfinding loop"
        std::string meaning;
        std::string tryThis;
        std::vector<std::string> evidence;
        std::string signature;
        std::vector<std::string> npcs, mods;
        DWORD       stuckThread = 0;
    };

    struct Guide { const char* key; const char* title; const char* meaning; const char* tryThis; };
    inline const Guide& GuideFor(const std::string& key)
    {
        static const Guide g[] = {
            { "openpapyrus", "Open Papyrus stopped the script engine and a script worker did not finish",
              "For a save, a load or a reset, Open Papyrus pauses its script workers and waits at most 5 seconds for them. A worker that does not finish is stuck inside a function that never returns (usually a native function from an SKSE plugin waiting on a lock), and Open Papyrus then closes the game on purpose.",
              "The Papyrus stack and call stack of the Open Papyrus worker below name the script and the native function that hung. Report it to the mod that owns that function (or to Open Papyrus with this folder)." },
            { "gpulost", "The graphics driver reset (GPU device lost)",
              "Direct3D reported the GPU device as removed: the driver crashed or was reset by Windows (TDR), or the GPU stopped responding. The game cannot draw anything after this.",
              "Update or clean-install the graphics driver, lower GPU load (ENB, texture size, upscalers, overclocks), check GPU temperatures. The reason code is in this verdict." },
            { "deadlock", "Deadlock: threads wait for each other",
              "Two or more threads each hold something the other one needs, so none of them can continue. This is a programming error, almost always in a mod's SKSE plugin or in the way two mods touch the same object.",
              "The LOCK WAITS section names the threads, the lock and the object. The mods on those threads' call stacks are the suspects; send this folder to their authors. Avoiding the situation that triggered it (the same NPC, spell or menu) usually avoids the freeze." },
            { "lockheld", "A game lock was never released",
              "The stuck thread waits for one of Skyrim's locks, and no thread that is still working holds it: something took the lock and never gave it back (a mod that returned early or hit an error while holding it).",
              "The mods on the call stack of the waiting thread and of the last holder are the suspects. Updating or removing the mod that patches that code usually fixes it." },
            { "saving", "Freeze while saving",
              "The game started writing a save and has not finished. Very large saves, scripts that keep running during the save, a mod hooking the save, or another program locking the save folder (OneDrive, antivirus) cause this.",
              "Keep the saves folder out of OneDrive and antivirus scanning, check the save size with ReSaver Plus and clean it, and wait a minute before closing the game." },
            { "file", "Stuck loading a file",
              "The game is waiting for a file read from the disk or an archive (BSA) that does not finish: a slow or failing drive, antivirus scanning every file, a broken archive, or a network/cloud folder.",
              "Exclude the game and mod folders from antivirus scanning, check the drive (SMART health, free space), and keep mods off network or cloud folders." },
            { "audio", "Audio hang",
              "The sound system is waiting for the audio device: a Bluetooth or USB headset that switched or disconnected, a device in exclusive mode, or an audio driver that stopped answering.",
              "Set a fixed default playback device in Windows, turn off exclusive mode for it, update the audio driver, and avoid switching headsets while playing." },
            { "gpu", "Waiting for the graphics driver",
              "The main thread is waiting for the GPU or its driver to finish: the GPU is overloaded, VRAM is full (textures are moved in and out), or the driver or an ENB/ReShade wrapper is stuck.",
              "Look at the VRAM line in the other files; lower texture resolution or ENB settings, update the driver, and test once without ENB/ReShade." },
            { "papyrus", "Script engine stuck",
              "The thread is running Papyrus scripts and does not come back: a script stuck in a loop, or a native function (from an SKSE plugin or the game) that never returns.",
              "The Papyrus stack names the script and function. The script's name tells the mod; a native function at the top points to an SKSE plugin." },
            { "havok", "Havok physics overload",
              "The physics simulation does not finish its step: too many physics objects or ragdolls in one place, objects stuck inside each other, or a physics mod (SMP hair/cloth, active ragdolls) going wild.",
              "Load an earlier save and avoid the spot, clear piles of bodies or items there, and test physics mods (HDT-SMP, ragdoll mods) one at a time." },
            { "animation", "Animation graph loop",
              "An animation behavior graph keeps sending events to itself: a behavior or animation mod (OAR/DAR conditions, Nemesis/Pandora output, a creature behavior) with a loop in it.",
              "Regenerate behaviors (Nemesis/Pandora), remove the animation mods added last, and check the NPCs named here." },
            { "pathfinding", "NPC pathfinding loop",
              "An NPC's path search through the navmesh does not end: broken or overlapping navmesh from a mod at this place, or an NPC trying to reach a spot it can never reach.",
              "Note the location and the NPCs named here. Leave the area, or load a save from before; the mods that edit this cell's navmesh are the suspects (Snapshot's undone-changes check can show them)." },
            { "menu", "Menu loop",
              "A menu (SkyUI, an MCM, a menu mod's Scaleform file) keeps processing or waits forever while it is open.",
              "The open menus are listed here. Close the game, then test without the menu mod named, or reset that mod's MCM settings." },
            { "loading", "Infinite loading screen",
              "The loading screen never finishes: the cell being loaded has a broken record, navmesh or object, or a script or SKSE plugin keeps the load from completing.",
              "Load a save made somewhere else, or use coc to go to a nearby cell first. Mods that edit the cell you were travelling to are the suspects." },
            { "modloop", "A mod is looping",
              "The main thread keeps running inside one mod's DLL and never returns to the game.",
              "Update or disable the mod named here and send this folder to its author." },
            { "unknown", "Freeze of an unrecognized kind",
              "None of the known freeze patterns matched.",
              "The call stacks below still show where the main thread is; post this folder when asking for help." },
        };
        for (const auto& x : g)
            if (key == x.key) return x;
        return g[sizeof(g) / sizeof(g[0]) - 1];
    }

    // CPU used by the thread over a short sample: busy (endless loop) or waiting
    inline int CpuPercent(DWORD tid, DWORD ms = 400)
    {
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
        if (!h) return -1;
        auto cpu = [&]() -> ULONGLONG {
            FILETIME c{}, e{}, k{}, u{};
            if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
            return ((static_cast<ULONGLONG>(k.dwHighDateTime) << 32) | k.dwLowDateTime) + ((static_cast<ULONGLONG>(u.dwHighDateTime) << 32) | u.dwLowDateTime);
        };
        const auto a = cpu();
        Sleep(ms);
        const auto b = cpu();
        CloseHandle(h);
        return static_cast<int>((b - a) / 100 / ms);  // 100 ns units -> percent of one core
    }

    inline std::string Category(const std::string& cls)
    {
        const auto c = Lower(cls);
        if (StartsWith(c, "codetasklet@") || c.find("@bsscript") != std::string::npos) return "papyrus";
        if (StartsWith(c, "hkb") || c.find("animationgraph") != std::string::npos || StartsWith(c, "hka") || c.find("behaviorgraph") != std::string::npos) return "animation";
        if (c.find("pathing") != std::string::npos || c.find("navmesh") != std::string::npos || c.find("movementpath") != std::string::npos || c.find("pathfind") != std::string::npos) return "pathfinding";
        if (StartsWith(c, "hkp") || StartsWith(c, "bhk") || StartsWith(c, "hknp") || StartsWith(c, "hkworld")) return "havok";
        if (c.find("saveload") != std::string::npos || c.find("savegame") != std::string::npos || c.find("saveform") != std::string::npos) return "saving";
        if (c.find("@bsresource") != std::string::npos || StartsWith(c, "bsfile") || c.find("archive") != std::string::npos || StartsWith(c, "nistream")) return "file";
        if (StartsWith(c, "bsaudio") || StartsWith(c, "bsxaudio") || c.find("soundhandle") != std::string::npos) return "audio";
        if (c.find("menu") != std::string::npos || StartsWith(c, "gfx") || c.find("scaleform") != std::string::npos) return "menu";
        return {};
    }

    inline std::string FrameSig(const Target& t, const AddressLibrary& al, const Module* exe, std::uint64_t rip)
    {
        const Module* m = t.Find(static_cast<std::uintptr_t>(rip));
        if (!m) return "?";
        if (m == exe) {
            auto l = al.Label(rip - m->base);  // " = ID 12345+0x4E"
            const auto at = l.find("ID ");
            if (at != std::string::npos) {
                l = l.substr(at);
                if (const auto plus = l.find('+'); plus != std::string::npos) l = l.substr(0, plus);
                return l;
            }
            return m->name + "+" + Hex((rip - m->base) & ~0xFFFull);
        }
        return m->name;
    }

    inline Result Classify(Session& s, const Context& ctx, ObjectScan& scan, Exports& ex, std::map<DWORD, std::vector<Found>>& objsOf,
        std::map<DWORD, std::vector<std::vector<PapyrusFrame>>>& papyrusOf)
    {
        Result r;
        std::map<DWORD, const Walk*> walk;
        std::map<DWORD, const Frozen*> frozen;
        for (const auto& [tid, w] : s.walks) walk[tid] = &w;
        for (const auto& f : s.threads) frozen[f.tid] = &f;

        DWORD stuck = s.mainTid;
        std::string key;

        // Open Papyrus early catch: the stuck one is the Open Papyrus worker still running a script
        DWORD opWorker = 0;
        for (const auto& [tid, w] : walk) {
            if (tid == s.mainTid) continue;
            bool inOp = false;
            for (std::size_t k = 0; k < w->frames.size() && k < 24; ++k)
                if (KindOf(s.target.Find(static_cast<std::uintptr_t>(w->frames[k].rip))) == Kind::kScriptEngine) { inOp = true; break; }
            if (inOp && !papyrusOf[tid].empty()) { opWorker = tid; break; }
        }

        if (ctx.openPapyrusStop) {
            key = "openpapyrus";
            if (opWorker) stuck = opWorker;
            r.evidence.push_back("caught about 2.5 seconds into Open Papyrus's 5-second wait for its script workers (the main thread waits inside OpenPapyrus.dll)");
        } else if (ctx.deviceRemoved) {
            key = "gpulost";
            char b[64]{};
            std::snprintf(b, sizeof(b), "0x%08lX", static_cast<unsigned long>(ctx.deviceRemoved));
            const char* why = ctx.deviceRemoved == static_cast<long>(0x887A0006) ? " (DXGI_ERROR_DEVICE_HUNG: the GPU stopped responding)" :
                              ctx.deviceRemoved == static_cast<long>(0x887A0005) ? " (DXGI_ERROR_DEVICE_REMOVED)" :
                              ctx.deviceRemoved == static_cast<long>(0x887A0007) ? " (DXGI_ERROR_DEVICE_RESET: the driver was reset)" :
                              ctx.deviceRemoved == static_cast<long>(0x887A0020) ? " (DXGI_ERROR_DRIVER_INTERNAL_ERROR)" : "";
            r.evidence.push_back(std::string("ID3D11Device::GetDeviceRemovedReason returned ") + b + why);
        } else if (s.lockText.find("DEADLOCK") != std::string::npos) {
            key = "deadlock";
            r.evidence.push_back("LOCK WAITS found threads waiting for each other in a circle");
        } else {
            // the main thread waits for a game lock: follow the holder, or call it a lock never released
            for (const auto& lw : s.waits) {
                if (lw.waiter != s.mainTid) continue;
                const DWORD holder = lw.writer ? lw.writer : (lw.regHolders.empty() ? 0 : lw.regHolders.front().first);
                if (!holder || !walk.count(holder)) {
                    key = "lockheld";
                    r.evidence.push_back("the main thread waits for lock " + Hex(lw.lock) + (lw.object.empty() ? std::string() : " (in " + lw.object + ")") +
                                         " and no live thread is found holding it");
                } else {
                    stuck = holder;
                    r.evidence.push_back("the main thread waits for a game lock held by thread " + std::to_string(holder) + "; that thread is analyzed below");
                }
                break;
            }
        }

        const Walk* w = walk.count(stuck) ? walk[stuck] : nullptr;
        if (key.empty() && ctx.saving && !ctx.loading) {
            key = "saving";
            r.evidence.push_back("a save was started and the game has not drawn a frame since");
        }
        // what the top of the stuck thread's stack is doing
        if (key.empty() && w) {
            for (std::size_t k = 0; k < w->frames.size() && k < 10; ++k) {
                const Module* m = s.target.Find(static_cast<std::uintptr_t>(w->frames[k].rip));
                const auto    kind = KindOf(m);
                if (kind == Kind::kGraphics) { key = "gpu"; r.evidence.push_back("frame #" + std::to_string(k) + " is in " + ModLabel(m)); break; }
                if (kind == Kind::kAudio) { key = "audio"; r.evidence.push_back("frame #" + std::to_string(k) + " is in " + m->name); break; }
                if (kind == Kind::kSystem) {
                    const auto fn = ex.Near(s.target, *m, static_cast<std::uint32_t>(w->frames[k].rip - m->base));
                    const auto lf = Lower(fn);
                    if (lf.find("readfile") != std::string::npos || lf.find("createfile") != std::string::npos || lf.find("queryattributesfile") != std::string::npos ||
                        lf.find("deviceiocontrolfile") != std::string::npos || lf.find("queryinformationfile") != std::string::npos || lf.find("queryfullattributesfile") != std::string::npos) {
                        key = "file";
                        r.evidence.push_back("frame #" + std::to_string(k) + " is " + m->name + "!" + fn + " (a file operation)");
                        break;
                    }
                    continue;  // other system frames (waits, locks) say nothing yet
                }
                break;  // the first game or mod frame ends the look at the top
            }
        }
        // the objects it is working on, nearest first
        if (key.empty() && frozen.count(stuck)) {
            const auto& objs = objsOf[stuck];
            for (const auto& o : objs) {
                if (o.depth > 0x6000) break;
                auto c = Category(o.cls);
                if (c.empty()) continue;
                if (c == "file" && !ctx.loading) continue;  // file objects are everywhere; only a strong signal while loading
                key = c;
                r.evidence.push_back("the stuck thread works on a " + o.cls + " object (" + std::to_string(o.depth) + " bytes into its stack)");
                break;
            }
        }
        if (key.empty() && ctx.loading) {
            key = "loading";
            r.evidence.push_back("the loading screen is open and its progress stopped");
        }
        const int cpu = CpuPercent(stuck);
        if (cpu >= 0) r.evidence.push_back("stuck thread " + std::to_string(stuck) + " CPU use over 0.4 s: " + std::to_string(cpu) + "% of one core (" + (cpu >= 60 ? "running non-stop: a loop" : "mostly waiting") + ")");
        if (key.empty() && w && cpu >= 60) {
            for (std::size_t k = 0; k < w->frames.size() && k < 12; ++k) {
                const Module* m = s.target.Find(static_cast<std::uintptr_t>(w->frames[k].rip));
                const auto    kind = KindOf(m);
                if (kind == Kind::kSystem) continue;
                if (kind == Kind::kMod) { key = "modloop"; r.evidence.push_back("the first non-Windows frame is in " + ModLabel(m)); }
                break;
            }
        }
        if (key.empty() && !ctx.menus.empty()) {
            const auto mm = Lower(ctx.menus);
            if (mm.find("menu") != std::string::npos && mm != "hud menu") {
                for (const auto& o : objsOf[stuck])
                    if (Category(o.cls) == "menu") { key = "menu"; r.evidence.push_back("menus open: " + ctx.menus); break; }
            }
        }
        if (key.empty()) key = "unknown";

        const auto& g = GuideFor(key);
        r.key = g.key;
        r.title = g.title;
        r.meaning = g.meaning;
        r.tryThis = g.tryThis;
        r.stuckThread = stuck;

        // signature: kind | first game/mod frames of the stuck thread (Windows frames skipped)
        std::string sig = r.key;
        std::set<std::string> modset;
        if (w) {
            int taken = 0;
            for (std::size_t k = 0; k < w->frames.size() && taken < 4; ++k) {
                const Module* m = s.target.Find(static_cast<std::uintptr_t>(w->frames[k].rip));
                const auto    kind = KindOf(m);
                if (kind == Kind::kSystem || kind == Kind::kUnknown) continue;
                sig += (taken ? " < " : " | ") + FrameSig(s.target, s.al, s.exe, w->frames[k].rip);
                ++taken;
            }
            for (const auto& fr : w->frames) {
                const Module* m = s.target.Find(static_cast<std::uintptr_t>(fr.rip));
                if (KindOf(m) == Kind::kMod) modset.insert(ModLabel(m));
            }
        }
        if (!papyrusOf[stuck].empty() && !papyrusOf[stuck].front().empty()) {
            const auto& top = papyrusOf[stuck].front().front();
            sig += " | " + top.script + "." + top.function;
        }
        r.signature = sig;
        r.mods.assign(modset.begin(), modset.end());

        // NPCs the stuck thread (and the main thread) work on
        std::set<std::string> npcs;
        for (const DWORD tid : { stuck, s.mainTid }) {
            for (const auto& o : objsOf[tid]) {
                if (o.depth > 0x6000) break;
                if (o.cls == "Character" || o.cls == "PlayerCharacter" || o.cls == "Actor") {
                    const auto a = ActorText(s.target, o.ptr, o.cls);
                    if (!a.empty()) npcs.insert(a);
                    if (npcs.size() >= 6) break;
                }
            }
        }
        r.npcs.assign(npcs.begin(), npcs.end());
        return r;
    }

    // ---------------------------------------------------------------- freeze history across sessions
    // FreezeHistory.dat: one tab-separated line per signature. FreezeHistory.txt is rewritten from it each time.
    struct HistoryEntry
    {
        std::string signature, title, first, last, latest;
        int         count = 0;
        std::set<std::string> locations, npcs, mods;
    };

    inline std::vector<std::string> SplitBy(const std::string& s, char sep)
    {
        std::vector<std::string> out;
        std::string cur;
        for (const char c : s) {
            if (c == sep) { out.push_back(cur); cur.clear(); }
            else cur += c;
        }
        out.push_back(cur);
        return out;
    }

    inline std::string JoinSet(const std::set<std::string>& s, const char* sep)
    {
        std::string out;
        for (const auto& x : s) out += (out.empty() ? "" : sep) + x;
        return out;
    }

    inline std::string Clean(std::string s)
    {
        for (auto& c : s)
            if (c == '\t' || c == '\n' || c == '\r' || c == ';') c = ' ';
        return s;
    }

    inline std::string Now()
    {
        const auto t = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &t);
        char b[32]{};
        std::strftime(b, sizeof(b), "%Y-%m-%d %H:%M", &tm);
        return b;
    }

    inline void UpdateHistory(const Context& ctx, const Result& r)
    {
        HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\TheWatcherFreezeHistory");
        if (mutex) WaitForSingleObject(mutex, 10000);
        const auto dat = ctx.root / L"FreezeHistory.dat";
        std::vector<HistoryEntry> all;
        {
            std::ifstream in(dat);
            std::string   line;
            while (std::getline(in, line)) {
                const auto f = SplitBy(line, '\t');
                if (f.size() < 9) continue;
                HistoryEntry e;
                e.signature = f[0];
                e.title = f[1];
                e.count = std::atoi(f[2].c_str());
                e.first = f[3];
                e.last = f[4];
                for (const auto& x : SplitBy(f[5], ';')) if (!x.empty()) e.locations.insert(x);
                for (const auto& x : SplitBy(f[6], ';')) if (!x.empty()) e.npcs.insert(x);
                for (const auto& x : SplitBy(f[7], ';')) if (!x.empty()) e.mods.insert(x);
                e.latest = f[8];
                all.push_back(std::move(e));
            }
        }
        auto it = std::find_if(all.begin(), all.end(), [&](const HistoryEntry& e) { return e.signature == r.signature; });
        if (it == all.end()) {
            HistoryEntry e;
            e.signature = Clean(r.signature);
            e.first = Now();
            all.push_back(std::move(e));
            it = all.end() - 1;
        }
        it->title = Clean(r.title);
        ++it->count;
        it->last = Now();
        it->latest = Narrow(ctx.folder.filename().wstring());
        if (!ctx.cell.empty() && it->locations.size() < 12) it->locations.insert(Clean(ctx.cell));
        for (const auto& n : r.npcs) if (it->npcs.size() < 16) it->npcs.insert(Clean(n));
        for (const auto& m : r.mods) if (it->mods.size() < 16) it->mods.insert(Clean(m));
        {
            std::ofstream out(dat, std::ios::trunc);
            for (const auto& e : all)
                out << e.signature << '\t' << e.title << '\t' << e.count << '\t' << e.first << '\t' << e.last << '\t' << JoinSet(e.locations, ";") << '\t'
                    << JoinSet(e.npcs, ";") << '\t' << JoinSet(e.mods, ";") << '\t' << e.latest << '\n';
        }
        std::sort(all.begin(), all.end(), [](const HistoryEntry& a, const HistoryEntry& b) { return a.last > b.last; });
        std::ofstream txt(ctx.root / L"FreezeHistory.txt", std::ios::trunc);
        txt << "The Watcher - freeze history (every session; the same freeze has the same signature)\n"
            << "Newest first. \"Latest report\" is the capture folder of the last time it happened.\n\n";
        for (const auto& e : all) {
            txt << e.title << "  -  " << e.count << (e.count == 1 ? " time" : " times") << ", first " << e.first << ", last " << e.last << "\n"
                << "  signature: " << e.signature << "\n";
            if (!e.locations.empty()) txt << "  where: " << JoinSet(e.locations, " | ") << "\n";
            if (!e.npcs.empty()) txt << "  NPCs: " << JoinSet(e.npcs, ", ") << "\n";
            if (!e.mods.empty()) txt << "  mods on the call chain: " << JoinSet(e.mods, ", ") << "\n";
            txt << "  latest report: " << e.latest << "\n\n";
        }
        if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
    }

    // ---------------------------------------------------------------- the analyzer CallStacks::Write runs
    inline std::function<void(Session&)> Analyzer(const Context& ctx, const fs::path& log, void (*logFn)(const fs::path&, const std::string&))
    {
        return [ctx, log, logFn](Session& s) {
            ObjectScan scan(s.target);
            Exports    ex;
            std::map<DWORD, std::vector<Found>>                          objsOf;
            std::map<DWORD, std::vector<std::vector<PapyrusFrame>>>      papyrusOf;
            bool openPapyrus = false;
            for (const auto& m : s.target.Modules())
                if (KindOf(&m) == Kind::kScriptEngine) openPapyrus = true;

            for (const auto& f : s.threads) {
                if (!f.ok) continue;
                objsOf[f.tid] = scan.Scan(f, f.tid == s.mainTid ? 64 * 1024 : 16 * 1024);
                papyrusOf[f.tid] = PapyrusStacks(s.target, scan, objsOf[f.tid]);
            }
            // labels: Open Papyrus workers, threads running Papyrus, with their script stacks
            for (const auto& [tid, w] : s.walks) {
                std::string note;
                bool inOp = false;
                for (const auto& fr : w.frames)
                    if (KindOf(s.target.Find(static_cast<std::uintptr_t>(fr.rip))) == Kind::kScriptEngine) { inOp = true; break; }
                if (inOp && tid != s.mainTid) note += "  [Open Papyrus script worker thread]\n";
                note += PapyrusText(papyrusOf[tid]);
                if (!note.empty()) s.notes[tid] = note;
            }

            const auto r = Classify(s, ctx, scan, ex, objsOf, papyrusOf);

            std::ostringstream v;
            v << "================================================================================\n"
              << "VERDICT: " << r.title << "\n"
              << "================================================================================\n"
              << "What it usually means: " << r.meaning << "\n\n"
              << "What to try: " << r.tryThis << "\n\n"
              << "Why this verdict:\n";
            for (const auto& e : r.evidence) v << "  - " << e << "\n";
            v << "\nCapture reason: " << ctx.reason << (ctx.loading ? " (during a loading screen)" : "") << "\n";
            if (!ctx.cell.empty()) v << "Where: " << ctx.cell << "\n";
            if (!ctx.menus.empty()) v << "Menus open: " << ctx.menus << "\n";
            if (!r.npcs.empty()) { v << "NPCs on the stuck thread:"; for (const auto& n : r.npcs) v << " " << n << ";"; v << "\n"; }
            if (!r.mods.empty()) { v << "Mod DLLs on the stuck thread's call chain:"; for (const auto& m : r.mods) v << " " << m << ";"; v << "\n"; }
            if (openPapyrus) v << "Open Papyrus is installed: OpenPapyrus.dll is the script engine here (not a suspect mod); its worker threads are labeled below.\n";
            if (ctx.paging) v << "WARNING: RAM was 85% full or more and Windows was paging hard at the time: everything was slowed by the page file.\n";
            if (!papyrusOf[r.stuckThread].empty()) v << "\nPapyrus on the stuck thread " << r.stuckThread << ":\n" << PapyrusText(papyrusOf[r.stuckThread]);
            v << "\nSIGNATURE: " << r.signature << "\n"
              << "(the same freeze gets the same signature every time; FreezeHistory.txt in the Watchdog folder groups them)\n\n";
            s.top = v.str() + "\n";

            {
                std::ofstream vf(ctx.folder / L"verdict.txt", std::ios::trunc);
                vf << v.str();
            }
            try { UpdateHistory(ctx, r); }
            catch (...) { logFn(log, "freeze history update failed"); }
            logFn(log, "verdict: " + r.title + " | signature: " + r.signature);
        };
    }

    // ---------------------------------------------------------------- report pruning: keep the newest of each kind
    inline std::string SignatureOf(const fs::path& folder)
    {
        std::ifstream in(folder / L"verdict.txt");
        std::string   line;
        while (std::getline(in, line))
            if (line.rfind("SIGNATURE: ", 0) == 0) return line.substr(11);
        return {};
    }
}
