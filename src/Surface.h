#pragma once

namespace Surface
{
    using Quad = std::array<RE::NiPoint3, 4>;
    struct Point { float x{}, y{}; };
    struct RemotePanel
    {
        Quad quad;
        unsigned slot{};
        std::uint64_t session{};
        bool powered{}, fitted{};
    };
    struct View
    {
        std::optional<Quad> screen;
        std::vector<RemotePanel> remotes;
        unsigned fittedSlot{};
        std::vector<RE::NiPoint3> marks;
        std::optional<RE::NiPoint3> target;
        std::string hint;
        bool powered{true}, ownerPowered{true};
        bool active{}, menu{}, address{}, fitted{}, preview{};
        Point cursor{.5f, .5f};
        Point menuOrigin{};
        Point menuCursor{};
        bool hasLink{};
        std::string text;
    };
    inline constexpr std::array ContextOptions{
        "Back", "Forward", "Reload", "Open address", "Copy link", "Paste", "Fullscreen video"};
    inline constexpr float MenuWidth = 178;
    inline constexpr float MenuRow = 24;
    float FitWidth(float width, float height);
    Point MenuOrigin(Point aim, float width, float height);
    RE::NiCamera* SceneCamera();
    bool Install();
    void Publish(View view);
    bool AutomaticSceneDepth();
    void SetAutomaticSceneDepth(bool enabled);
    bool SceneDepthSampling();
    bool ReverseSampledDepth();
    void SetSceneDepthSampling(bool enabled);
    void SetReverseSampledDepth(bool enabled);
    HWND Window();
}

