#pragma once
#include <json/json.h>

namespace Browser
{
    constexpr int Width = 1024;
    constexpr int Height = 576;

    inline constexpr unsigned SlotCount = 4; // Local TV plus three possible remote players.
    class UseSlot
    {
    public:
        explicit UseSlot(unsigned slot);
        ~UseSlot();
        UseSlot(const UseSlot&) = delete;
        UseSlot& operator=(const UseSlot&) = delete;
    private:
        unsigned previous_;
    };
    void SetPresentation(unsigned slot, bool audible, bool fullQuality);
    void Suspend(unsigned slot);

    struct Frame
    {
        unsigned width{};
        unsigned height{};
        std::vector<unsigned char> pixels;
    };

    struct Crop { float left{}, top{}, right{1}, bottom{1}; };
    Crop CurrentCrop();
    bool AdBlocking();
    void SetAdBlocking(bool enabled);
    struct Playback {
        std::string video;
        double seconds{};
        bool paused{true}, ready{}, fullscreen{};
    };
    Playback CurrentPlayback();
    std::optional<Playback> TakePlaybackAction();
    void Start();
    void Request(std::string method, Json::Value params = Json::objectValue);
    void Navigate(std::string url, bool user = false);
    void Mouse(const char* type, int x, int y, int buttons, int button, int delta = 0, int clicks = 1);
    void Key(UINT message, WPARAM key, LPARAM flags, HWND gameWindow);
    std::optional<Frame> ReadFrame();
    std::string Status();
    std::string ContextLink();
    bool Editing();
}

