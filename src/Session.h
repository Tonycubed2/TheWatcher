#pragma once
// (17) How the game session ends, and the notice about the previous one.
namespace Session
{
	// From the frame hook, once a second (main thread): the game's own Quit flag, the GPU device state.
	void EverySecond();
	// SKSE PostLoadGame: a few seconds later, a short top-left notice if the previous session did not end cleanly.
	void AfterSaveLoad();
	// DllMain DLL_PROCESS_DETACH: a_processExit is true when ExitProcess is unloading the plugin.
	void OnDetach(bool a_processExit);
}
