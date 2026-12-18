#pragma once
#include <string>
namespace Independent
{
    void Start();
    void GameReady(); // called after game-dependent initialization
    bool Active();
    void Frame();
    void LoadStart();
    void LoadProgress();
    void LoadEnd();
    // (12) The main thread is compiling shaders right now: keeps the helper from treating the pause as a freeze
    void ShaderCompiling();
    // (17) session facts for the helper's verdicts and the LastSession summary
    void SetCell(const std::string& a_text);
    void SetMenus(const std::string& a_text);
    void Saving();
    void LoadDone();
    void QuitSeen();
    void CleanDetach();
    void DeviceRemoved(long a_hr);
    bool PendingManual();
    bool PendingAutomatic();
    void Acknowledge(bool manual);
    class Guard {
    public:
        explicit Guard(bool capture = false);
        ~Guard();
        explicit operator bool() const { return held_; }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    private:
        void* shared_ = nullptr;
        bool held_ = false;
        bool capture_ = false;
    };
}
