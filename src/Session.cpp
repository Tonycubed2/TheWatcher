#include "PCH.h"
#include "Session.h"
#include "Independent.h"
#include "Util.h"

// (17) The helper (TheWatcherDump.exe) outlives the game, so it is the one that writes LastSession.txt when the
// game process ends: exit code, whether the game's own Quit was chosen, whether the plugin saw an orderly unload,
// errors the game kept running through. This side only reports those facts, and shows the helper's summary of
// the previous session on the next save load.
namespace Session
{
	namespace
	{
		bool          g_quitReported = false;
		long          g_deviceState = 0;
		std::uint32_t g_seconds = 0;
		bool          g_noticeQueued = false;

		std::string ReadLine(std::istream& a_in, const char* a_prefix)
		{
			std::string line;
			while (std::getline(a_in, line)) {
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (line.rfind(a_prefix, 0) == 0) return line.substr(std::strlen(a_prefix));
			}
			return {};
		}
	}

	void EverySecond()
	{
		if (!g_quitReported) {
			if (const auto main = RE::Main::GetSingleton(); main && main->GetRuntimeData().quitGame) {
				g_quitReported = true;
				Independent::QuitSeen();
				spdlog::info("Session: the game's Quit was chosen (clean exit)");
			}
		}
		// GPU device lost (driver reset, TDR, GPU hang): checked every 5 seconds, reported once per state change
		if (++g_seconds % 5 == 0) {
			if (const auto device = RE::BSGraphics::Renderer::GetDevice()) {
				const long hr = static_cast<long>(device->GetDeviceRemovedReason());
				if (hr != g_deviceState) {
					g_deviceState = hr;
					Independent::DeviceRemoved(hr);
					if (hr) spdlog::critical("GPU DEVICE LOST: GetDeviceRemovedReason returned 0x{:08X} (the graphics driver reset or the GPU stopped responding)", static_cast<std::uint32_t>(hr));
				}
			}
		}
	}

	void AfterSaveLoad()
	{
		if (g_noticeQueued) return;  // once per game launch
		g_noticeQueued = true;
		const auto dir = Util::WatchdogDir();
		std::thread([dir] {
			std::this_thread::sleep_for(std::chrono::seconds(4));
			std::ifstream in(dir / "LastSession.txt");
			if (!in) return;
			const auto id = ReadLine(in, "SESSION ID: ");
			in.clear();
			in.seekg(0);
			const auto notice = ReadLine(in, "NOTICE: ");
			if (id.empty() || notice.empty()) return;  // a clean end writes no notice
			std::string shown;
			{
				std::ifstream s(dir / "LastSession.shown");
				std::getline(s, shown);
			}
			if (shown == id) return;
			{
				std::ofstream s(dir / "LastSession.shown", std::ios::trunc);
				s << id << '\n';
			}
			spdlog::info("Session: previous session notice: {}", notice);
			if (const auto task = SKSE::GetTaskInterface()) {
				task->AddTask([notice] { RE::SendHUDMessage::ShowHUDMessage(("The Watcher: " + notice).c_str(), nullptr, false); });
			}
		}).detach();
	}

	void OnDetach(bool a_processExit)
	{
		if (a_processExit) Independent::CleanDetach();
	}
}
