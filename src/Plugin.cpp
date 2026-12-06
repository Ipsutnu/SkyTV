#include <deque>
#include <map>
#include "SkyBridgeAPI.h"
#include <bit>
#include <random>
#include "Browser.h"
#include "Surface.h"
#include <spdlog/sinks/basic_file_sink.h>
#include <RE/T/TESHavokUtilities.h>


namespace
{
    using Point = RE::NiPoint3;
    using Quad = Surface::Quad;
    struct Model { Quad aperture; Point base; float frontHeading; };
    const std::array<Model, 10> models{{
#include "ModelApertures.inc"
    }};
    constexpr wchar_t depthSection[] = L"Depth";
    std::filesystem::path depthIni;
    std::atomic_bool remoteAutoPower{}, remoteStartMuted{};
    std::atomic_bool debug{};

    class DiagnosticSink final : public spdlog::sinks::base_sink<std::mutex>
    {
    public:
        explicit DiagnosticSink(std::filesystem::path path) : path_(std::move(path)) {}
    private:
        void sink_it_(const spdlog::details::log_msg& message) override
        {
            if (!file_) file_ = std::make_unique<spdlog::sinks::basic_file_sink_mt>(path_.string(), true);
            file_->log(message);
        }
        void flush_() override { if (file_) file_->flush(); }
        std::filesystem::path path_;
        std::unique_ptr<spdlog::sinks::basic_file_sink_mt> file_;
    };

    void ApplyLogging(bool enabled)
    {
        debug = enabled;
        spdlog::set_level(enabled ? spdlog::level::debug : spdlog::level::off);
        spdlog::flush_on(spdlog::level::debug);
    }

    void SaveSetting(const wchar_t* section, const wchar_t* key, bool enabled)
    {
        if (depthIni.empty()) return;
        if (!WritePrivateProfileStringW(section, key, enabled ? L"1" : L"0", depthIni.c_str())) {
            const auto error = GetLastError();
            SKSE::log::error("SkyTV settings: cannot write {} (Win32 {})", depthIni.string(), error);
        }
    }

    void LoadDepthSettings()
    {
        std::error_code error;
        depthIni = std::filesystem::absolute(L"Data/SKSE/Plugins/SkyTV.ini", error);
        if (error) {
            SKSE::log::warn("SkyTV depth settings: cannot resolve INI path ({})", error.value());
            depthIni.clear();
            return;
        }
        remoteAutoPower = GetPrivateProfileIntW(L"Gameplay", L"RemoteTVsStartOn", 0, depthIni.c_str()) != 0;
        remoteStartMuted = GetPrivateProfileIntW(L"Gameplay", L"RemoteTVsStartMuted", 0, depthIni.c_str()) != 0;
        ApplyLogging(GetPrivateProfileIntW(L"Diagnostics", L"DetailedLogging", 0, depthIni.c_str()) != 0);
        Surface::SetAutomaticSceneDepth(GetPrivateProfileIntW(depthSection, L"AutoDetectReverseZ", 1, depthIni.c_str()) != 0);
        Surface::SetSceneDepthSampling(GetPrivateProfileIntW(depthSection, L"SceneDepthSampling", 0, depthIni.c_str()) != 0);
        Surface::SetReverseSampledDepth(GetPrivateProfileIntW(depthSection, L"ForceReverseZ", 0, depthIni.c_str()) != 0);
        SKSE::log::info("SkyTV depth settings: loaded auto={} manual={} reverse={} from {}",
            Surface::AutomaticSceneDepth(), Surface::SceneDepthSampling(), Surface::ReverseSampledDepth(), depthIni.string());
    }

    void SaveDepthSettings()
    {
        SaveSetting(depthSection, L"AutoDetectReverseZ", Surface::AutomaticSceneDepth());
        SaveSetting(depthSection, L"SceneDepthSampling", Surface::SceneDepthSampling());
        SaveSetting(depthSection, L"ForceReverseZ", Surface::ReverseSampledDepth());
    }

    constexpr auto modelsPlugin = "SkyTVModels.esp";
    constexpr RE::FormID firstModel = 0x800;
    constexpr int firstModelMode = 6;
    RE::ObjectRefHandle modelRef;
    std::optional<std::size_t> modelIndex;
    constexpr float reach = 1300;
    constexpr float activateReach = 300;
    constexpr float hostReach = 4096;
    RE::ObjectRefHandle previewModel;
    RE::FormID previewCell{};
    bool previewCollisionDisabled{};
    float placeYaw{}, placeTilt{}, placeHeight{}, placeScale{1.f};
    bool sizingKey{};
    constexpr std::array sizes{96.f, 144.f, 216.f, 320.f, 480.f};
    constexpr std::array labels{"Small", "Medium", "Large", "Extra large", "Cinema"};
    constexpr std::array corners{"top left", "top right", "bottom right", "bottom left"};
    WNDPROC nextWindow{};
    std::atomic_bool tv{}, addressOpen{};
    std::atomic_bool addressCancelled{};
    std::mutex addressMutex;
    std::wstring address;
    std::string placementError;
    std::optional<Quad> screen;
    Point screenAnchor{};
    RE::FormID screenCell{}, screenWorld{}, placementCell{}, placementWorld{};
    int placement = -1;
    bool powered = true;
    bool guestMode{};
    int audioSlot = -1;
    namespace OnlineTV {
        bool CanBroadcast();
        unsigned FocusSlot();
        void ClearFocus();
        void MakeRoomForOwner(const RE::NiPoint3&);
    }
    std::array<bool, 256> capturedTVKeys{};
    int tvVolume = 100;

    void UpdateTVAudio(const RE::NiPoint3& listener, const std::optional<RE::NiPoint3>& source)
    {
        static auto next = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now < next) return;
        next = now + std::chrono::milliseconds(200);
        const auto distance = source ? (*source - listener).Length() : 0.f;
        const auto falloff = std::max(0.f, distance - 1000.f) / 1000.f;
        const auto gain = source ? (tvVolume / 100.f) / (1.f + falloff * falloff) : 0.f;
        Json::Value params;
        params["expression"] = std::format("globalThis.__skytvAudio?.({:.4f},{:.4f})", gain,
            std::min(.30f, .10f + falloff * .08f));
        Browser::Request("Runtime.evaluate", std::move(params));
    }
    void SetPower(bool on)
    {
        Browser::UseSlot ownerPage(0);
        powered = on;
        if (on) {
            if (auto* player = RE::PlayerCharacter::GetSingleton()) OnlineTV::MakeRoomForOwner(player->GetPosition());
            audioSlot = 0;
        } else if (audioSlot == 0) audioSlot = -1;
        Json::Value params;
        params["expression"] = on ? "globalThis.__skytvPower?.(true)" : "globalThis.__skytvPower?.(false)";
        Browser::Request("Runtime.evaluate", params);
    }
    std::vector<Point> marks;
    int mouseButtons{};
    int clickCount{1};
    DWORD lastClick{};
    Surface::Point lastClickPosition{}, lastMouse{};
    bool contextMenu{}, fitted{}, consumeF{};
    Surface::Point fitCursor{.5f, .5f};
    bool suppressActivate{};
    std::optional<std::pair<RE::INPUT_DEVICE, std::uint32_t>> activateButton;
    Surface::Point menuOrigin{.5f, .5f};
    Surface::Point menuCursor{.5f, .5f};
    std::string addressSubmitted;
    bool (*frameworkOpen)(){};

    std::string Utf8(std::wstring_view input)
    {
        if (input.empty()) return {};
        const auto size = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
        std::string result(size, '\0');
        WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), result.data(), size, nullptr, nullptr);
        return result;
    }

    std::wstring ReadClipboard()
    {
        if (!OpenClipboard(Surface::Window())) return {};
        std::wstring value;
        if (const auto data = GetClipboardData(CF_UNICODETEXT)) {
            if (auto* text = static_cast<const wchar_t*>(GlobalLock(data))) {
                value = text;
                GlobalUnlock(data);
            }
        }
        CloseClipboard();
        return value;
    }

    void WriteClipboard(const std::string& value)
    {
        if (value.empty() || !OpenClipboard(Surface::Window())) return;
        const auto length = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
        if (length > 0) {
            const auto data = GlobalAlloc(GMEM_MOVEABLE, length * sizeof(wchar_t));
            if (auto* text = static_cast<wchar_t*>(GlobalLock(data))) {
                MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, text, length);
                GlobalUnlock(data);
                if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data)) {
                    CloseClipboard();
                    return;
                }
            }
            if (data) GlobalFree(data);
        }
        CloseClipboard();
    }

    void OpenAddress()
    {
        std::scoped_lock lock(addressMutex);
        address.clear();
        addressOpen = true;
    }

    bool TypingInTV()
    {
        Browser::UseSlot page(guestMode ? OnlineTV::FocusSlot() : 0);
        return (tv || (guestMode && OnlineTV::CanBroadcast())) && (addressOpen || Browser::Editing());
    }

    LRESULT CALLBACK GameWindow(HWND window, UINT message, WPARAM key, LPARAM flags)
    {
        Browser::UseSlot page(guestMode ? OnlineTV::FocusSlot() : 0);
        const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
        const bool keyboard = down || message == WM_KEYUP || message == WM_SYSKEYUP ||
            message == WM_CHAR || message == WM_IME_COMPOSITION || message == WM_DEADCHAR;
        if ((tv || (guestMode && OnlineTV::CanBroadcast())) && keyboard) {
            if (!TypingInTV() && message == WM_SYSKEYDOWN && key == VK_F4)
                return CallWindowProcW(nextWindow, window, message, key, flags);
            const bool ctrl = GetKeyState(VK_CONTROL) < 0;
            if (down && ctrl && key == 'L' && !TypingInTV()) {
                OpenAddress();
                return 0;
            }
            if (addressOpen) {
                std::scoped_lock lock(addressMutex);
                if (down && key == VK_ESCAPE) {
                    addressOpen = false;
                    addressCancelled = true;
                } else if (down && key == VK_RETURN) {
                    addressSubmitted = Utf8(address);
                    addressOpen = false;
                } else if (down && ctrl && key == 'V') {
                    const auto paste = ReadClipboard();
                    address += paste.substr(0, 4096 - std::min<std::size_t>(address.size(), 4096));
                } else if (message == WM_CHAR && key == VK_BACK && !address.empty()) {
                    if (IS_LOW_SURROGATE(address.back())) address.pop_back();
                    if (!address.empty()) address.pop_back();
                } else if (message == WM_CHAR && key >= 32 && key != 127 && address.size() < 4096) {
                    address += static_cast<wchar_t>(key);
                }
                return 0;
            }
            if (Browser::Editing()) {
                if (down && ctrl && key == 'V') {
                    Json::Value text;
                    text["text"] = Utf8(ReadClipboard());
                    Browser::Request("Input.insertText", text);
                } else if (message == WM_IME_COMPOSITION) {
                    Browser::Key(message, key, flags, window);
                }
                return 0;
            }
        }
        return CallWindowProcW(nextWindow, window, message, key, flags);
    }

    void SendEditingKey(unsigned scan, bool released)
    {
        Browser::UseSlot page(guestMode ? OnlineTV::FocusSlot() : 0);
        const auto layout = GetKeyboardLayout(0);
        const auto extended = scan >= 0x80;
        const auto code = extended ? (0xE000u | (scan & 0x7Fu)) : scan;
        const auto key = MapVirtualKeyExW(code, MAPVK_VSC_TO_VK_EX, layout);
        if (!key || (key == 'V' && GetKeyState(VK_CONTROL) < 0)) return;
        const LPARAM flags = LPARAM(1 | ((scan & 0x7Fu) << 16) |
            (extended ? 1u << 24 : 0u) | (released ? 3u << 30 : 0u));
        Browser::Key(released ? WM_KEYUP : WM_KEYDOWN, key, flags, Surface::Window());
        if (released) return;
        BYTE state[256]{};
        wchar_t chars[8]{};
        if (!GetKeyboardState(state)) return;
        const auto count = ToUnicodeEx(key, code & 0xFF, state, chars, int(std::size(chars)), 0, layout);
        if (count > 0 && chars[0] >= 32 && chars[0] != 127) {
            Json::Value text;
            text["text"] = Utf8(std::wstring(chars, count));
            Browser::Request("Input.insertText", text);
        } else if (key == VK_RETURN) {
            Browser::Key(WM_CHAR, VK_RETURN, flags, Surface::Window());
        }
    }

    bool Install()
    {
        if (!Surface::Install()) return false;
        if (nextWindow) return true;
        nextWindow = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(Surface::Window(), GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(&GameWindow)));
        if (!nextWindow) SKSE::log::warn("SkyTV: failed to install window text input");
        return nextWindow != nullptr;
    }

    bool Ray(Point& origin, Point& direction, float x = 1000, float y = 1000)
    {
        const auto camera = Surface::SceneCamera();
        if (!camera || !camera->WindowPointToRay(static_cast<int>(x), static_cast<int>(y), origin, direction, 2000, 2000))
            return false;
        return direction.Unitize() > 0.0001f;
    }

    std::optional<Point> HitWorld(RE::PlayerCharacter& player, const Point& from, const Point& direction, float distance, const RE::TESObjectREFR* ignore = nullptr)
    {
        auto* cell = player.GetParentCell();
        auto* world = cell ? cell->GetbhkWorld() : nullptr;
        if (!world) return {};
        const float scale = RE::bhkWorld::GetWorldScale();
        RE::CFilter filter{};
        player.GetCollisionFilterInfo(filter);
        const RE::BSReadLockGuard lock{world->worldLock};
        RE::bhkPickData pick{};
        pick.rayInput.from = RE::hkVector4(from * scale);
        pick.rayInput.to = RE::hkVector4((from + direction * distance) * scale);
        pick.rayInput.filterInfo.filter = (filter.filter & 0xFFFF0000) | static_cast<unsigned>(RE::COL_LAYER::kProjectile);
        world->PickObject(pick);
        if (!pick.rayOutput.HasHit()) return {};
        if (pick.rayOutput.rootCollidable) {
            const auto* ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
            if (ref && (ref == ignore || ref == &player)) return {};
        }
        return from + direction * (distance * pick.rayOutput.hitFraction);
    }

    struct ScreenHit { float u, v, distance; };
    std::optional<ScreenHit> HitScreen(const Quad& q, const Point& origin, const Point& direction)
    {
        for (int triangle = 0; triangle < 2; ++triangle) {
            const auto a = q[triangle + 1] - q[0];
            const auto b = q[triangle + 2] - q[0];
            const auto p = direction.Cross(b);
            const auto determinant = a.Dot(p);
            if (std::abs(determinant) < 0.0001f) continue;
            const auto offset = origin - q[0];
            const auto t = offset.Cross(a);
            const float u = offset.Dot(p) / determinant;
            const float v = direction.Dot(t) / determinant;
            const float distance = b.Dot(t) / determinant;
            if (distance < 0 || distance > reach || u < 0 || v < 0 || u + v > 1) continue;
            if (triangle == 0) return ScreenHit{u + v, v, distance};
            return ScreenHit{u, u + v, distance};
        }
        return {};
    }

    Point RotateAround(Point p, const Point& axis, float angle)
    {
        return p * std::cos(angle) + axis.Cross(p) * std::sin(angle) +
            axis * (axis.Dot(p) * (1 - std::cos(angle)));
    }

    bool WithinTVRange(const Quad& quad, const Point& point)
    {
        auto normal = (quad[1] - quad[0]).Cross(quad[2] - quad[0]);
        if (normal.Unitize() > 0.001f) {
            if ((point - quad[0]).Dot(normal) > 0) normal = normal * -1;
            if (const auto hit = HitScreen(quad, point, normal); hit && hit->distance <= activateReach)
                return true;
        }
        for (std::size_t i = 0; i < quad.size(); ++i) {
            const auto edge = quad[(i + 1) % quad.size()] - quad[i];
            const float lengthSquared = edge.Dot(edge);
            if (lengthSquared < .001f) continue;
            const auto offset = point - quad[i];
            const auto nearest = edge * std::clamp(offset.Dot(edge) / lengthSquared, 0.f, 1.f);
            if ((offset - nearest).Length() <= activateReach) return true;
        }
        return false;
    }

    std::optional<Quad> Preset(int index, const Point& origin, const Point& direction,
        const std::optional<Point>& target)
    {
        auto right = direction.Cross({0, 0, 1});
        if (right.Unitize() < .01f) return {};
        right = RotateAround(right, {0, 0, 1}, placeYaw);
        const auto up = RotateAround({0, 0, 1}, right, placeTilt);
        const float width = sizes[index] * placeScale;
        const auto center = target ? *target - direction * 4 : origin + direction * std::max(170.f, width);
        const auto row = right * (width * .5f);
        const auto column = up * (width * 9.f / 32.f);
        const auto base = center + Point{0, 0, placeHeight - width * 9.f / 32.f};
        return Quad{base - row + column * 2, base + row + column * 2, base + row, base - row};
    }

    bool Validate(Quad& q, const Point& eye)
    {
        const auto normal = (q[1] - q[0]).Cross(q[2] - q[0]);
        auto unit = normal;
        if (unit.Unitize() < 12) return false;
        if (std::abs((q[3] - q[0]).Dot(unit)) > 15) return false;
        q[3] = q[3] - unit * (q[3] - q[0]).Dot(unit);
        for (std::size_t i = 0; i < q.size(); ++i) {
            const auto first = q[(i + 1) % 4] - q[i];
            const auto second = q[(i + 2) % 4] - q[(i + 1) % 4];
            if (first.Length() < 8 || first.Cross(second).Dot(unit) < 10) return false;
        }
        const auto offset = unit * ((eye - q[0]).Dot(unit) > 0 ? 1.2f : -1.2f);
        for (auto& corner : q) corner += offset;
        return true;
    }

    void RemoveModel()
    {
        if (const auto ref = modelRef.get()) {
            ref->Disable();
            ref->SetDelete(true);
        }
        modelRef = {};
        modelIndex.reset();
    }

    void ClearModelPreview()
    {
        if (auto ref = previewModel.get()) {
            ref->Disable();
            ref->SetDelete(true);
        }
        previewModel = {};
        previewCell = 0;
        previewCollisionDisabled = false;
    }

    unsigned CountModelGeometry(RE::NiAVObject& object)
    {
        if (object.AsGeometry()) return 1;
        unsigned count = 0;
        if (const auto* node = object.AsNode()) {
            for (const auto& child : node->GetChildren()) {
                if (child) count += CountModelGeometry(*child);
            }
        }
        return count;
    }

    RE::FormID ExteriorWorld(const RE::Actor& player)
    {
        const auto* cell = player.GetParentCell();
        const auto* world = cell && cell->IsExteriorCell() ? player.GetWorldspace() : nullptr;
        return world ? world->GetFormID() : 0;
    }

    std::optional<Quad> ModelScreen(const RE::TESObjectREFR& ref, const Model& model)
    {
        static RE::FormID lastReference{};
        auto* root = ref.Get3D();
        if (!root) return {};
        if (lastReference != ref.GetFormID()) {
            lastReference = ref.GetFormID();
            SKSE::log::info("SkyTV: model {:08X} loaded, geometry count={}, hidden={}",
                lastReference, CountModelGeometry(*root), root->GetAppCulled());
        }
        Quad world;
        for (std::size_t i = 0; i < world.size(); ++i) world[i] = root->world * model.aperture[i];
        return world;
    }

    struct ModelPose { Point position, angles; RE::NiMatrix3 rotation; float scale; };
    namespace OnlineTV { void Placed(const ModelPose* pose); }

    std::optional<ModelPose> GetModelPose(RE::PlayerCharacter& player, const Model& model,
        const Point& origin, const Point& direction, const std::optional<Point>& target)
    {
        Point flat{direction.x, direction.y, 0};
        if (flat.Unitize() < .01f) return {};
        float distance = target ? (*target - origin).Dot(flat) : 160.f;
        distance = std::clamp(distance, 55.f, 380.f);
        const auto anchor = origin + flat * distance;
        const auto old = modelRef.get();
        const float startZ = target ? target->z + 24.f : origin.z + 16.f;
        auto floor = HitWorld(player, {anchor.x, anchor.y, startZ}, {0, 0, -1}, 320, old.get());
        if (!floor && target && startZ < origin.z)
            floor = HitWorld(player, anchor + Point{0, 0, 16}, {0, 0, -1}, 320, old.get());
        if (!floor) return {};
        const float heading = std::atan2(-flat.x, -flat.y) - model.frontHeading - placeYaw;
        const auto tiltAxis = Point{-std::cos(model.frontHeading), std::sin(model.frontHeading), 0};
        RE::NiMatrix3 pitch;
        pitch.MakeRotation(placeTilt, tiltAxis);
        RE::NiMatrix3 yaw;
        yaw.EulerAnglesToAxesZXY({0, 0, heading});
        const auto rotation = yaw * pitch;
        const auto& m = rotation.entry;
        const Point angles{std::asin(std::clamp(-m[2][1], -1.f, 1.f)),
            std::atan2(m[2][0], m[2][2]), std::atan2(m[0][1], m[1][1])};
        const auto position = *floor - rotation * (model.base * placeScale) + Point{0, 0, .7f + placeHeight};
        return ModelPose{position, angles, rotation, placeScale};
    }

    void UpdateModelPreview(RE::PlayerCharacter& player, std::size_t index, const ModelPose& pose)
    {
        auto* cell = player.GetParentCell();
        if (previewCell != cell->GetFormID()) ClearModelPreview();
        auto ref = previewModel.get();
        if (!ref) {
            auto* data = RE::TESDataHandler::GetSingleton();
            auto* form = data->LookupForm<RE::TESObjectSTAT>(firstModel + static_cast<RE::FormID>(index), modelsPlugin);
            if (!form) return;
            previewModel = data->CreateReferenceAtLocation(form, pose.position, pose.angles, cell,
                player.GetWorldspace(), nullptr, nullptr, {}, false, true);
            ref = previewModel.get();
            if (!ref) return;
            previewCell = cell->GetFormID();
            ref->SetTemporary();
        }
        if (auto* root = ref->Get3D()) {
            if (root->GetAppCulled()) root->SetAppCulled(false);
            if (!previewCollisionDisabled) {
                ref->SetCollision(false);
                previewCollisionDisabled = true;
            }
            if (root->parent) {
                const auto parent = root->parent->world.Invert();
                root->local.translate = parent * pose.position;
                root->local.rotate = parent.rotate * pose.rotation;
                root->local.scale = parent.scale * pose.scale;
            } else {
                root->local.translate = pose.position;
                root->local.rotate = pose.rotation;
                root->local.scale = pose.scale;
            }
            RE::NiUpdateData update{};
            root->Update(update);
        }
    }

    bool SpawnModel(RE::PlayerCharacter& player, std::size_t index, const Point& origin,
        const Point& direction, const std::optional<Point>& target)
    {
        auto* data = RE::TESDataHandler::GetSingleton();
        auto* form = data->LookupForm<RE::TESObjectSTAT>(firstModel + static_cast<RE::FormID>(index), modelsPlugin);
        if (!form) {
            placementError = "Enable SkyTVModels.esp to place this model";
            SKSE::log::warn("SkyTV: FormID local {:03X} ausente em {}", firstModel + index, modelsPlugin);
            return false;
        }
        const auto* modelPath = form->GetModel();
        if (!modelPath || !*modelPath) {
            placementError = "The TV record has no mesh path";
            SKSE::log::warn("SkyTV: model {} has no MODL in the ESP", index + 1);
            return false;
        }
        const auto mesh = std::string("Meshes") + char(92) + modelPath;
        RE::BSResourceNiBinaryStream resource(mesh);
        if (!resource.good()) {
            placementError = "TV mesh missing from the MO2 virtual Data directory";
            SKSE::log::warn("SkyTV: missing asset: {}", mesh);
            return false;
        }
        const auto pose = GetModelPose(player, models[index], origin, direction, target);
        if (!pose) {
            placementError = "Aim at a nearby floor or support";
            SKSE::log::info("SkyTV: model {} has no support at the aimed point", index + 1);
            return false;
        }
        auto newHandle = data->CreateReferenceAtLocation(form, pose->position, pose->angles,
            player.GetParentCell(), player.GetWorldspace(), nullptr, nullptr, {}, false, true);
        const auto ref = newHandle.get();
        if (!ref) {
            placementError = "Failed to create the TV";
            SKSE::log::warn("SkyTV: failed to create model reference {}", index + 1);
            return false;
        }
        ref->SetTemporary();
        if (ref->IsDisabled()) ref->Enable(false);
        if (pose->scale != 1.f) ref->SetScale(pose->scale);
        RemoveModel();
        OnlineTV::Placed(&*pose);
        modelRef = newHandle;
        modelIndex = index;
        screenAnchor = pose->position;
        // Read the actual world transform once the NIF is attached.
        screen.reset();
        screenCell = player.GetParentCell()->GetFormID();
        screenWorld = ExteriorWorld(player);
        SKSE::log::info("SkyTV: model {} created as {:08X}, mesh {}", index + 1, ref->GetFormID(), mesh);
        return true;
    }

    void StopTV()
    {
        Browser::UseSlot page(guestMode ? OnlineTV::FocusSlot() : 0);
        if (mouseButtons & 1) Browser::Mouse("mouseReleased", int(lastMouse.x), int(lastMouse.y), 0, 1);
        mouseButtons = 0;
        tv = false;
        fitted = false;
        guestMode = false;
        OnlineTV::ClearFocus();
        addressOpen = false;
        contextMenu = false;
    }

    void Reset()
    {
        ClearModelPreview();
        StopTV();
        RemoveModel();
        screen.reset();
        SetPower(false);
        marks.clear();
        placement = -1;
        screenCell = screenWorld = placementCell = 0;
        Surface::Publish({});
    }

    void Place(int mode)
    {
        ClearModelPreview();
        if (!Install()) {
            SKSE::log::error("SkyTV: renderer or keyboard input unavailable");
            RE::SendHUDMessage::ShowHUDMessage("SkyTV: renderer or keyboard input unavailable");
            return;
        }
        StopTV();
        placementError.clear();
        placement = mode;
        SKSE::log::info("SkyTV: selected {} {}", mode >= firstModelMode ? "model" : "screen", 
            mode >= firstModelMode ? mode - firstModelMode + 1 : mode + 1);
        placeYaw = placeTilt = placeHeight = 0;
        placeScale = 1.f;
        sizingKey = false;
        placementCell = 0;
        marks.clear();
    }

    void Consume(RE::ButtonEvent& event)
    {
        event.SetIDCode(std::numeric_limits<std::uint32_t>::max());
        event.SetUserEvent(RE::BSFixedString{});
        event.GetRuntimeData().value = 0;
        event.GetRuntimeData().heldDownSecs = 0;
    }

    void HandleTypingButton(RE::ButtonEvent& button)
    {
        Browser::UseSlot page(guestMode ? OnlineTV::FocusSlot() : 0);
        if (button.GetDevice() != RE::INPUT_DEVICE::kKeyboard || addressOpen) return;
        const auto key = button.GetIDCode();
        if (key == 1) {
            if (button.IsDown()) {
                capturedTVKeys[key] = true;
                Json::Value params;
                params["expression"] = "globalThis.__skytvBlurEditing?.()";
                Browser::Request("Runtime.evaluate", params);
            }
        } else if (key == 0x0E) {
            static float nextRepeat = 0.40f;
            if (button.IsDown() || button.IsUp()) {
                nextRepeat = 0.40f;
                SendEditingKey(key, button.IsUp());
            } else if (button.IsPressed()) {
                const auto held = button.GetRuntimeData().heldDownSecs;
                if (held >= nextRepeat) {
                    SendEditingKey(key, false);
                    nextRepeat = held + 0.045f;
                }
            }
        } else if (button.IsDown() || button.IsUp()) {
            SendEditingKey(key, button.IsUp());
        }
    }

    class InputTypingHook
    {
        using Dispatcher = RE::BSTEventSource<RE::InputEvent*>;
        using Dispatch = void (*)(Dispatcher*, RE::InputEvent* const*);
        static inline Dispatch original{};
        static inline RE::BSTEventSink<RE::InputEvent*>* input{};
        static inline bool forwarding{};

        static void Filter(Dispatcher* dispatcher, RE::InputEvent* const* events)
        {
            if (!TypingInTV()) {
                original(dispatcher, events);
                return;
            }

            input->ProcessEvent(events, dispatcher);
            std::vector<std::pair<RE::InputEvent*, RE::InputEvent*>> links;
            RE::InputEvent* motion{};
            auto** tail = &motion;
            for (auto* event = events ? *events : nullptr; event; event = event->next) {
                if (!fitted && (event->eventType == RE::INPUT_EVENT_TYPE::kMouseMove ||
                    event->eventType == RE::INPUT_EVENT_TYPE::kThumbstick)) {
                    links.emplace_back(event, event->next);
                    *tail = event;
                    tail = &event->next;
                }
            }
            *tail = nullptr;
            forwarding = true;
            original(dispatcher, &motion);
            forwarding = false;
            for (auto [event, next] : links) event->next = next;
        }

    public:
        static bool Forwarding() { return forwarding; }

        static void Install(RE::BSTEventSink<RE::InputEvent*>* sink)
        {
            if (original || REL::Module::IsVR()) return;
            const auto call = REL::Relocation<std::uintptr_t>{REL::RelocationID(67315, 68617)}.address() + 0x7B;
            if (*reinterpret_cast<const std::uint8_t*>(call) != 0xE8) {
                SKSE::log::warn("SkyTV: input dispatch hook unavailable");
                return;
            }
            input = sink;
            original = reinterpret_cast<Dispatch>(SKSE::GetTrampoline().write_call<5>(call, &Filter, true));
            SKSE::log::info("SkyTV: typing input filter installed before dispatch");
        }
    };

    void ContextAction(int row, const std::string& link)
    {
        Json::Value params;
        switch (row) {
        case 0:
        case 1:
            params["expression"] = row == 0 ? "history.back()" : "history.forward()";
            Browser::Request("Runtime.evaluate", params);
            break;
        case 2: Browser::Request("Page.reload"); break;
        case 3: OpenAddress(); break;
        case 4: WriteClipboard(link); break;
        case 6:
            params["expression"] = "globalThis.__skytvFullscreen?.().catch(e => console.warn(e))";
            params["userGesture"] = true;
            Browser::Request("Runtime.evaluate", params);
            break;
        case 5:
            if (Browser::Editing()) {
                params["text"] = Utf8(ReadClipboard());
                Browser::Request("Input.insertText", params);
            }
            break;
        default: break;
        }
    }

#include "OnlineTV.inc"

    void UpdatePermissionTarget(RE::PlayerCharacter& player)
    {
        auto picked = RE::FormID{};
        if (const auto* pick = RE::CrosshairPickData::GetSingleton()) {
            if (const auto target = pick->GetActiveTarget().get()) {
                if (const auto* actor = target->As<RE::Actor>(); actor && actor != &player)
                    picked = actor->GetFormID();
            }
        }
        if (!picked) {
            Point origin, direction;
            if (Ray(origin, direction)) {
                float nearest = 700.f;
                const auto* world = player.GetWorldspace();
                for (const auto& [id, peer] : OnlineTV::peers) {
                    const auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
                    if (!actor || !actor->Get3D() || actor->GetWorldspace() != world ||
                        (!world && actor->GetParentCell() != player.GetParentCell())) continue;
                    const auto base = actor->GetPosition() - origin;
                    for (const float height : {25.f, 65.f, 100.f}) {
                        const auto offset = base + Point{0.f, 0.f, height};
                        const auto along = offset.Dot(direction);
                        if (along > 0.f && along < nearest && (offset - direction * along).Length() <= 38.f) {
                            picked = id;
                            nearest = along;
                        }
                    }
                }
            }
        }
        if (picked) {
            OnlineTV::aimedAt = picked;
            OnlineTV::lastAim = OnlineTV::Clock::now();
        }
    }

    class Input final : public RE::BSTEventSink<RE::InputEvent*>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* events,
            RE::BSTEventSource<RE::InputEvent*>*) override
        {
            if (InputTypingHook::Forwarding()) return RE::BSEventNotifyControl::kContinue;
            const auto ui = RE::UI::GetSingleton();
            const auto player = RE::PlayerCharacter::GetSingleton();
            const auto cell = player ? player->GetParentCell() : nullptr;
            if (!ui || !cell) return RE::BSEventNotifyControl::kContinue;
            const auto cellID = cell->GetFormID();
            const bool sameScreenSpace = screenCell &&
                (screenWorld ? screenWorld == ExteriorWorld(*player) : screenCell == cellID);
            if (screenCell && (!sameScreenSpace || (player->GetPosition() - screenAnchor).Length() > hostReach)) {
                StopTV();
                RemoveModel();
                screen.reset();
                SetPower(false);
                screenCell = screenWorld = 0;
            }
            if ((tv && !sameScreenSpace) ||
                ((tv || guestMode) && GetForegroundWindow() != Surface::Window())) StopTV();
            OnlineTV::Tick(*player, screenCell != 0);
            if (guestMode && !OnlineTV::FocusSlot()) StopTV();
            std::optional<Point> audioSource;
            if (audioSlot == 0 && screenCell && sameScreenSpace && powered) audioSource = screenAnchor;
            for (const auto& [_, remote] : OnlineTV::remotes) {
                if (!remote.browserSlot || audioSlot != int(remote.browserSlot)) continue;
                if (const auto panel = OnlineTV::Panel(remote))
                    audioSource = ((*panel)[0] + (*panel)[2]) * .5f;
            }
            const unsigned focused = guestMode ? OnlineTV::FocusSlot() : 0;
            for (unsigned slot = 0; slot < Browser::SlotCount; ++slot) {
                if (!audioSource || int(slot) != audioSlot)
                    Browser::SetPresentation(slot, false, focused == slot);
            }
            if (audioSource) {
                Browser::SetPresentation(unsigned(audioSlot), true, focused == unsigned(audioSlot));
                Browser::UseSlot audioPage{unsigned(audioSlot)};
                UpdateTVAudio(player->GetPosition(), audioSource);
            }
            Browser::UseSlot inputPage(focused);
            if (!OnlineTV::remotes.empty()) Install();
            const bool frameworkActive = frameworkOpen && frameworkOpen();
            const bool paused = ui->GameIsPaused();
            if (screenCell && !frameworkActive && !paused) UpdatePermissionTarget(*player);
            if (!frameworkActive) {
                if (OnlineTV::Clock::now() - OnlineTV::lastAim > std::chrono::seconds(2))
                    OnlineTV::aimedAt = 0;
            }
            OnlineTV::PublishControllerMenu();
            if (frameworkActive || paused || ui->IsMenuOpen(RE::Console::MENU_NAME) ||
                ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
                if (tv || guestMode) StopTV();
                Surface::Publish({});
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto ref = modelRef.get();
            if (modelIndex) screen = ref && sameScreenSpace ? ModelScreen(*ref, models[*modelIndex]) : std::nullopt;
            if (tv && (!screen || !WithinTVRange(*screen, player->GetPosition()))) StopTV();
            if ((!screen || !sameScreenSpace) && OnlineTV::remotes.empty() && placement < 0 && !activateButton && !consumeF) {
                Surface::Publish({});
                return RE::BSEventNotifyControl::kContinue;
            }
            if (placement == 5 && placementCell && placementCell != cellID &&
                (!player->GetWorldspace() || placementWorld != player->GetWorldspace()->GetFormID())) marks.clear();
            if (placement >= 0) {
                const auto* worldspace = player->GetWorldspace();
                placementWorld = worldspace ? worldspace->GetFormID() : 0;
            }
            if (placement >= 0) placementCell = cellID;

            Point origin, direction;
            if (!Ray(origin, direction)) return RE::BSEventNotifyControl::kContinue;
            const auto hit = screen && sameScreenSpace ? HitScreen(*screen, origin, direction) : std::nullopt;
            OnlineTV::aimed = 0;
            float remoteDistance = reach;
            if (!tv && placement < 0) {
                for (const auto& [key, remote] : OnlineTV::remotes) {
                    if (!OnlineTV::InSpace(remote, *player)) continue;
                    if (const auto panel = OnlineTV::Panel(remote)) {
                        if (const auto touch = HitScreen(*panel, origin, direction)) {
                            if ((origin + direction * touch->distance - player->GetPosition()).Length() > activateReach ||
                                touch->distance >= remoteDistance) continue;
                            const auto shell = remote.shell.get();
#if SKY_GUEST_BUILD
                            static bool tracedPick = false;
                            const bool tracePick = !tracedPick && spdlog::should_log(spdlog::level::debug);
                            if (tracePick) SKSE::log::debug("FG test: before remote TV occlusion raycast");
#endif
                            const auto block = HitWorld(*player, origin, direction, touch->distance + 4, shell.get());
#if SKY_GUEST_BUILD
                            if (tracePick) {
                                SKSE::log::debug("FG test: after remote TV occlusion raycast");
                                tracedPick = true;
                            }
#endif
                            if (block && (*block - origin).Length() + 3 < touch->distance) continue;
                            remoteDistance = touch->distance;
                            OnlineTV::aimed = key;
                        }
                    }
                }
            }
            const auto ghost = previewModel.get();
            const auto world = hit || placement >= 0 ?
                HitWorld(*player, origin, direction, reach, ghost ? ghost.get() : ref.get()) : std::nullopt;
            const bool front = !modelIndex || !screen ||
                direction.Dot(((*screen)[1] - (*screen)[0]).Cross((*screen)[3] - (*screen)[0])) > 0;
            bool aimed = hit && front && (!world || (*world - origin).Length() + 3.f >= hit->distance);
            const bool canActivate = aimed && hit &&
                (origin + direction * hit->distance - player->GetPosition()).Length() <= activateReach;
            auto pixels = aimed ? Surface::Point{hit->u * (Browser::Width - 1), hit->v * (Browser::Height - 1)} : lastMouse;
            const auto link = contextMenu ? Browser::ContextLink() : std::string{};
            RECT client{};
            GetClientRect(Surface::Window(), &client);
            const float width = float(client.right), height = float(client.bottom);
            const auto updateFit = [&] {
                const float w = Surface::FitWidth(width, height);
                const float h = w * Browser::Height / Browser::Width;
                if (w <= 0 || h <= 0) return;
                const float u = (fitCursor.x * width - (width - w) / 2) / w;
                const float v = (fitCursor.y * height - (height - h) / 2) / h;
                aimed = u >= 0 && u <= 1 && v >= 0 && v <= 1;
                pixels = aimed ? Surface::Point{u * (Browser::Width - 1), v * (Browser::Height - 1)} : lastMouse;
            };
            if (guestMode) {
                aimed = false;
                if (const auto remote = OnlineTV::remotes.find(OnlineTV::watching); remote != OnlineTV::remotes.end()) {
                    if (const auto panel = OnlineTV::Panel(remote->second)) {
                        if (const auto touch = HitScreen(*panel, origin, direction)) {
                            aimed = true;
                            pixels = {touch->u * (Browser::Width - 1), touch->v * (Browser::Height - 1)};
                        }
                    }
                }
            }
            if (fitted) updateFit();
            if ((tv || (guestMode && OnlineTV::CanBroadcast())) && aimed && !contextMenu && !addressOpen &&
                (int(pixels.x) != int(lastMouse.x) || int(pixels.y) != int(lastMouse.y))) {
                lastMouse = pixels;
                Browser::Mouse("mouseMoved", int(pixels.x), int(pixels.y), mouseButtons, 0);
            }

            bool closeTV = false;
            bool cancelPlacement = false;
            std::string submitted;
            {
                std::scoped_lock lock(addressMutex);
                submitted = std::exchange(addressSubmitted, {});
            }
            if (!submitted.empty() && (tv || (guestMode && OnlineTV::CanBroadcast()))) Browser::Navigate(std::move(submitted), true);
            for (auto* event = events ? *events : nullptr; event; event = event->next) {
                if (TypingInTV() && fitted && event->eventType == RE::INPUT_EVENT_TYPE::kThumbstick) {
                    auto& stick = static_cast<RE::ThumbstickEvent&>(*event);
                    stick.xValue = stick.yValue = 0.f;
                    continue;
                }
                if ((contextMenu || fitted) && event->eventType == RE::INPUT_EVENT_TYPE::kMouseMove && width > 0 && height > 0) {
                    auto& motion = static_cast<RE::MouseMoveEvent&>(*event);
                    if (guestMode && !OnlineTV::CanBroadcast()) { motion.mouseInputX = motion.mouseInputY = 0; continue; }
                    auto& cursor = contextMenu ? menuCursor : fitCursor;
                    cursor.x = std::clamp(cursor.x + motion.mouseInputX / width, 0.f, 1.f);
                    cursor.y = std::clamp(cursor.y + motion.mouseInputY / height, 0.f, 1.f);
                    if (!contextMenu && !addressOpen) {
                        updateFit();
                        if (aimed) {
                            lastMouse = pixels;
                            Browser::Mouse("mouseMoved", int(pixels.x), int(pixels.y), mouseButtons, 0);
                        }
                    }
                    motion.mouseInputX = motion.mouseInputY = 0;
                    continue;
                }
                auto* button = event->AsButtonEvent();
                if (!button) continue;
                const auto device = button->GetDevice();
                const auto key = button->GetIDCode();
                const bool keyboard = device == RE::INPUT_DEVICE::kKeyboard;
                const bool mouse = device == RE::INPUT_DEVICE::kMouse;
                if (keyboard && key < capturedTVKeys.size() && capturedTVKeys[key]) {
                    if (!button->IsPressed()) capturedTVKeys[key] = false;
                    Consume(*button);
                    continue;
                }
                if (TypingInTV() && !mouse) {
                    HandleTypingButton(*button);
                    Consume(*button);
                    continue;
                }
                if (keyboard && key == 0x10 && (sizingKey || (placement >= 0 && placement != 5))) {
                    sizingKey = !button->IsUp();
                    Consume(*button);
                    continue;
                }
                if (placement >= 0 && placement != 5 && mouse && (key == 8 || key == 9)) {
                    if (button->IsDown()) {
                        const float step = key == 8 ? 1.f : -1.f;
                        if (sizingKey)
                            placeScale = std::clamp(placeScale * (step > 0 ? 1.1f : 1.f / 1.1f), .25f, 4.f);
                        else if (GetAsyncKeyState(VK_CONTROL) < 0)
                            placeHeight = std::clamp(placeHeight + step * 8.f, -120.f, 320.f);
                        else if (GetAsyncKeyState(VK_SHIFT) < 0)
                            placeTilt = std::clamp(placeTilt + step * .0872665f, -.785398f, .785398f);
                        else placeYaw = std::remainder(placeYaw + step * .174533f, 6.2831853f);
                    }
                    Consume(*button);
                    continue;
                }
                if (activateButton && *activateButton == std::pair{device, key}) {
                    if (!button->IsPressed()) {
                        activateButton.reset();
                        suppressActivate = false;
                    }
                    Consume(*button);
                    continue;
                }
                if (button->IsDown() && keyboard && key == 1 && (tv || guestMode || placement >= 0)) {
                    capturedTVKeys[key] = true;
                    if (addressCancelled.exchange(false)) {}
                    else if (contextMenu) contextMenu = false;
                    else if (tv || guestMode) closeTV = true;
                    else cancelPlacement = true;
                    Consume(*button);
                    continue;
                }
                if (keyboard && key == 0x21 && (consumeF || (tv || guestMode))) {
                    if (button->IsDown() && !consumeF) {
                        fitted = !fitted;
                        fitCursor = {.5f, .5f};
                        contextMenu = false;
                    }
                    consumeF = button->IsPressed();
                    Consume(*button);
                    continue;
                }
                if (keyboard && (tv || guestMode) &&
                    (key == 0x31 || key == 0x0D || key == 0x0C || key == 0x4E || key == 0x4A)) {
                    if (button->IsDown()) {
                        capturedTVKeys[key] = true;
                        if (key == 0x31) {
                            const auto slot = guestMode ? int(OnlineTV::FocusSlot()) : 0;
                            audioSlot = audioSlot == slot ? -1 : slot;
                        }
                        else tvVolume = std::clamp(tvVolume + ((key == 0x0D || key == 0x4E) ? 10 : -10), 0, 100);
                    }
                    Consume(*button);
                    continue;
                }
                if (keyboard && key == 0x10 && (tv || guestMode)) {
                    if (button->IsDown()) {
                        capturedTVKeys[key] = true;
                        if (guestMode) OnlineTV::StopWatching(OnlineTV::watching);
                        else SetPower(false);
                        closeTV = true;
                    }
                    Consume(*button);
                    continue;
                }
                const bool isActivate = !TypingInTV() && button->QUserEvent() == RE::UserEvents::GetSingleton()->activate;
                if (guestMode && isActivate && button->IsDown()) {
                    activateButton = std::pair{device, key};
                    Consume(*button);
                    closeTV = true;
                    continue;
                }
                if (guestMode && mouse && !OnlineTV::CanBroadcast()) {
                    Consume(*button);
                    continue;
                }
                if (fitted && keyboard && !isActivate) {
                    Consume(*button);
                    continue;
                }
                if (isActivate && button->IsDown() && !suppressActivate && OnlineTV::aimed &&
                    (!canActivate || remoteDistance < hit->distance)) {
                    auto& remote = OnlineTV::remotes.at(OnlineTV::aimed);
                    if (player->IsSneaking() || !remote.hidden) {
                        suppressActivate = true;
                        activateButton = std::pair{button->GetDevice(), button->GetIDCode()};
                        Consume(*button);
                        if (player->IsSneaking()) {
                            OnlineTV::StopWatching(OnlineTV::aimed);
                            remote.hidden = !remote.hidden;
                        } else if (OnlineTV::StartWatching(remote)) {
                            const auto selected = OnlineTV::aimed;
                            StopTV();
                            OnlineTV::watching = selected;
                            guestMode = true;
                            return RE::BSEventNotifyControl::kContinue;
                        } else {
                            RE::SendHUDMessage::ShowHUDMessage("TV limit reached (3)");
                        }
                        continue;
                    }
                }
                if (!suppressActivate && button->IsDown() &&
                    isActivate &&
                    (canActivate || placement >= 0)) {
                    activateButton = {device, key};
                    suppressActivate = true;
                    Consume(*button);
                    if (placement < 0 && canActivate && player->IsSneaking()) {
                        Reset();
                        return RE::BSEventNotifyControl::kContinue;
                    }
                    if (placement >= 0) {
                        std::optional<Quad> candidate;
                        if (placement >= firstModelMode) {
                            if (SpawnModel(*player, static_cast<std::size_t>(placement - firstModelMode), origin, direction, world)) {
                                ClearModelPreview();
                                placement = -1;
                                marks.clear();
                                Browser::Start();
                                SetPower(true);
                            }
                            continue;
                        }
                        if (placement == 5) {
                            if (!world) {
                                placementError = "Aim at a surface with collision";
                                continue;
                            }
                            placementError.clear();
                            marks.push_back(*world);
                            if (marks.size() < 4) continue;
                            Quad q{marks[0], marks[1], marks[2], marks[3]};
                            if (Validate(q, origin)) candidate = q;
                            else {
                                placementError = "Invalid corners. Mark all four again";
                                marks.clear();
                                continue;
                            }
                        } else {
                            candidate = Preset(placement, origin, direction, world);
                        }
                        if (candidate) {
                            RemoveModel();
                            OnlineTV::Placed(nullptr);
                            screen = candidate;
                            screenAnchor = ((*candidate)[0] + (*candidate)[1] + (*candidate)[2] + (*candidate)[3]) * 0.25f;
                            screenCell = cellID;
                            screenWorld = ExteriorWorld(*player);
                            placement = -1;
                            marks.clear();
                            Browser::Start();
                            SetPower(true);
                            SKSE::log::debug("SkyTV: screen placed in cell {:08X}", cellID);
                        }
                    } else if (tv) {
                        closeTV = true;
                    } else {
                        tv = true;
                        Browser::Start();
                        if (!powered) SetPower(true);
                        lastMouse = pixels;
                        Browser::Mouse("mouseMoved", int(pixels.x), int(pixels.y), 0, 0);
                    }
                    continue;
                }
                if ((!tv && !(guestMode && OnlineTV::CanBroadcast())) || !mouse) continue;
                if (key > 1 && key != 8 && key != 9) continue;
                const bool pressed = button->IsDown();
                const bool released = button->IsUp();
                Consume(*button);
                if (addressOpen) continue;
                if (contextMenu) {
                    if (key == 0 && pressed) {
                        const auto start = Surface::MenuOrigin({menuOrigin.x * width, menuOrigin.y * height}, width, height);
                        const float x = menuCursor.x * width;
                        const float y = menuCursor.y * height - start.y;
                        if (x >= start.x && x < start.x + Surface::MenuWidth &&
                            y >= 0 && y < Surface::MenuRow * Surface::ContextOptions.size()) {
                            ContextAction(int(y / Surface::MenuRow), link);
                        }
                        contextMenu = false;
                    } else if (key == 1 && pressed) contextMenu = false;
                    continue;
                }
                if (key == 0 && ((pressed && aimed) || (released && (mouseButtons & 1)))) {
                    if (pressed) {
                        const DWORD now = GetTickCount();
                        clickCount = now - lastClick <= GetDoubleClickTime() &&
                            std::abs(lastClickPosition.x - pixels.x) <= 5 &&
                            std::abs(lastClickPosition.y - pixels.y) <= 5 ? clickCount % 3 + 1 : 1;
                        lastClick = now;
                        lastClickPosition = pixels;
                        mouseButtons |= 1;
                    } else mouseButtons &= ~1;
                    Browser::Mouse(pressed ? "mousePressed" : "mouseReleased", int(pixels.x), int(pixels.y),
                        mouseButtons, 1, 0, clickCount);
                } else if (key == 1 && pressed && aimed) {
                    Browser::Mouse("mousePressed", int(pixels.x), int(pixels.y), mouseButtons | 2, 2);
                    Browser::Mouse("mouseReleased", int(pixels.x), int(pixels.y), mouseButtons, 2);
                    contextMenu = true;
                    menuOrigin = fitted ? fitCursor : Surface::Point{.5f, .5f};
                    menuCursor = menuOrigin;
                } else if (key >= 8 && pressed && aimed) {
                    Browser::Mouse("mouseWheel", int(pixels.x), int(pixels.y), mouseButtons, 0, key == 8 ? -140 : 140);
                }
            }
            if (closeTV) StopTV();
            if (cancelPlacement) {
                ClearModelPreview();
                placement = -1;
                marks.clear();
            }

            Surface::View view;
            if (screen && (screenWorld ? screenWorld == ExteriorWorld(*player) : screenCell == cellID)) {
                const auto center = ((*screen)[0] + (*screen)[2]) * .5f;
                auto toPanel = center - origin;
                const float distance = toPanel.Unitize();
                const auto normal = ((*screen)[1] - (*screen)[0]).Cross((*screen)[3] - (*screen)[0]);
                if ((!modelIndex || toPanel.Dot(normal) > 0) && distance > 1)
                    view.screen = screen;
                view.ownerPowered = view.powered = powered;
            }
            if (placement >= 0) {
                if (placement == 5) {
                    view.marks = marks;
                    view.target = world;
                    view.hint = "Activate: mark corner " + std::string(corners[marks.size()]) + "  |  Esc: cancel";
                } else if (placement >= firstModelMode) {
                    const auto& model = models[placement - firstModelMode];
                    view.screen.reset();
                    if (const auto pose = GetModelPose(*player, model, origin, direction, world)) {
                        UpdateModelPreview(*player, placement - firstModelMode, *pose);
                        Quad preview;
                        for (std::size_t i = 0; i < preview.size(); ++i)
                            preview[i] = pose->position + pose->rotation * (model.aperture[i] * pose->scale);
                        view.screen = preview;
                    } else {
                        if (auto preview = previewModel.get(); preview && preview->Get3D())
                            preview->Get3D()->SetAppCulled(true);
                        view.target = origin + direction * 100.f;
                    }
                    view.hint = "Activate: place TV " + std::to_string(placement - firstModelMode + 1) + " on support  |  Esc: cancel";
                } else {
                    view.screen = Preset(placement, origin, direction, world);
                    view.hint = "Activate: place screen  |  Esc: cancel";
                }
                view.preview = placement != 5;
                if (placement != 5) view.hint += "  |  Scroll: rotate  |  Shift: tilt  |  Ctrl: height  |  Q+scroll: size";
                if (!placementError.empty()) view.hint = placementError + "  |  " + view.hint;
            } else if (tv) {
                view.active = true;
                view.fitted = fitted;
                if (fitted) view.cursor = fitCursor;
                view.menu = contextMenu;
                view.menuOrigin = menuOrigin;
                view.menuCursor = menuCursor;
                view.hasLink = !link.empty();
                view.address = addressOpen;
                if (view.address) {
                    std::scoped_lock lock(addressMutex);
                    view.text = Utf8(address) + "|";
                    view.hint = "Enter: open  |  Esc: close address";
                } else {
                    view.hint = Browser::Editing() ? "Typing | Enter: submit | Esc: stop typing" :
                        "TV mode | F: camera | Q: power off | N: mute | +/-: volume | Esc: exit | Ctrl+L: address";
                }
            } else if (canActivate) {
                if (player->IsSneaking()) view.hint = "Activate: remove SkyTV";
                else view.hint = !powered ? "Activate: enter TV mode" : modelIndex ? "Activate: SkyTV model " + std::to_string(*modelIndex + 1)
                    : "Activate: SkyTV screen";
            }
            for (const auto& [key, remote] : OnlineTV::remotes) {
                if (remote.hidden || !OnlineTV::InSpace(remote, *player)) continue;
                if (const auto panel = OnlineTV::Panel(remote)) {
                    if ((player->GetPosition() - (*panel)[0]).Length() < hostReach) {
                        Browser::UseSlot page(remote.browserSlot);
                        const auto video = OnlineTV::Decode(remote);
                        const bool active = remote.browserSlot && (OnlineTV::sourceSession == key ||
                            (remote.powered && !video.empty() && Browser::CurrentPlayback().video == video));
                        view.remotes.push_back({*panel, remote.browserSlot, key, active,
                            guestMode && fitted && key == OnlineTV::watching});
                    }
                }
            }
            if (OnlineTV::aimed && !canActivate && !tv && placement < 0) {
                const auto& remote = OnlineTV::remotes.at(OnlineTV::aimed);
                if (player->IsSneaking()) view.hint = remote.hidden ? "Activate: show SkyTV" : "Activate: hide SkyTV";
                else if (!remote.hidden) view.hint = "Activate: enter TV mode";
            }
            if (guestMode) {
                view.fitted = fitted;
                view.active = OnlineTV::CanBroadcast();
                if (view.active && fitted) view.cursor = fitCursor;
                view.fittedSlot = OnlineTV::FocusSlot();
                const auto target = std::ranges::find(view.remotes, OnlineTV::watching, &Surface::RemotePanel::session);
                view.powered = target != view.remotes.end() && target->powered;
                if (OnlineTV::CanBroadcast()) {
                    view.menu = contextMenu;
                    view.menuOrigin = menuOrigin;
                    view.menuCursor = menuCursor;
                    view.hasLink = !link.empty();
                    view.address = addressOpen;
                    if (view.address) {
                        std::scoped_lock lock(addressMutex);
                        view.text = Utf8(address) + "|";
                    }
                    view.hint = view.address ? "Enter: open | Esc: close address" :
                        Browser::Editing() ? "Typing | Enter: submit | Esc: stop typing" :
                        "Shared video control | Choose a video | Ctrl+L: address | F: camera | Esc: exit";
                } else view.hint = "TV mode | F: camera | Q: power off | N: mute | +/-: volume | Esc: exit";
            }
#if SKY_GUEST_BUILD
            // Passive aiming must not start the DXGI/ImGui overlay.
            static std::string lastNativeHint;
            static auto nextNativeHint = std::chrono::steady_clock::time_point{};
            if (!guestMode && !tv && placement < 0 && OnlineTV::aimed && !view.hint.empty()) {
                const auto now = std::chrono::steady_clock::now();
                if (lastNativeHint != view.hint && now >= nextNativeHint) {
                    SKSE::log::debug("FG test: before native HUD hint");
                    RE::SendHUDMessage::ShowHUDMessage(view.hint.c_str());
                    SKSE::log::debug("FG test: after native HUD hint");
                    lastNativeHint = view.hint;
                    nextNativeHint = now + std::chrono::seconds(2);
                }
                view.hint.clear();
            } else {
                lastNativeHint.clear();
            }
#endif
            Surface::Publish(std::move(view));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    namespace Menu
    {
        struct Vec2 { float x{}, y{}; };
        bool (*button)(const char*, Vec2){};
        bool (*checkbox)(const char*, bool*){};
        void (*text)(const char*, const char*){};

        void (*available)(Vec2*){};
        float (*cursorX)(){};
        void (*setCursorX)(float){};
        void (*sameLine)(float, float){};
        void (*spacing)(){};
        void (*itemMin)(Vec2*){};
        void* (*drawList)(){};
        void (*rectFill)(void*, Vec2, Vec2, unsigned, float, int){};

#if !SKY_GUEST_BUILD
#include "TVThumbnails.inc"

        void Center(float width)
        {
            if (!available || !cursorX || !setCursorX) return;
            Vec2 space;
            available(&space);
            setCursorX(cursorX() + std::max(0.f, (space.x - width) / 2.f));
        }

        void DrawPreview(int index, float width, bool model)
        {
            if (!itemMin || !drawList || !rectFill) return;
            Vec2 origin;
            itemMin(&origin);
            auto* draw = drawList();
            if (model) {
                const auto scale = std::min(width / 40.f, 2.35f);
                origin.x += (width - 36 * scale) / 2.f;
                origin.y += 8.f + (66.f - 28 * scale) / 2.f;
                for (const auto& run : thumbnails[index]) {
                    const Vec2 min{origin.x + run.x * scale, origin.y + run.y * scale};
                    rectFill(draw, min, {min.x + run.length * scale, min.y + scale}, run.color, 0.f, 0);
                }
            } else {
                const float panel = (width - 16.f) * std::sqrt(sizes[index] / sizes.back());
                const float x = origin.x + (width - panel) / 2.f, y = origin.y + 28.f - panel * .28125f;
                rectFill(draw, {x, y}, {x + panel, y + panel * .5625f}, 0xFFC49964, 3.f, 0);
                rectFill(draw, {x + 2, y + 2}, {x + panel - 2, y + panel * .5625f - 2}, 0xFF302923, 2.f, 0);
            }
        }

        void TVCards(bool model)
        {
            Vec2 space{526.f, 0.f};
            if (available) available(&space);
            constexpr float gap = 7.f;
            const int columns = sameLine ? std::clamp(int((space.x + gap) / 83.f), 1, 5) : 1;
            const float width = std::clamp((space.x - gap * (columns - 1)) / columns, 38.f, 106.f);
            const int count = model ? int(models.size()) : int(sizes.size());
            for (int index = 0; index < count; ++index) {
                if (index % columns == 0) {
                    const auto items = std::min(columns, count - index);
                    Center(items * width + (items - 1) * gap);
                } else sameLine(0.f, gap);
                const auto title = model ? "TV " + std::to_string(index + 1) : std::string(labels[index]);
                const auto label = (model ? "\n\n\n\n" : "\n\n\n") + title;
                if (button(label.c_str(), {width, model ? 99.f : 74.f}))
                    SKSE::GetTaskInterface()->AddTask([index, model] { Place(model ? firstModelMode + index : index); });
                DrawPreview(index, width, model);
            }
        }

        void TVs()
        {
            TVCards(true);
            TVCards(false);
            if (spacing) spacing();
            Center(106.f);
            if (button("Manual", {106.f, 0.f})) SKSE::GetTaskInterface()->AddTask([] { Place(5); });
            if (spacing) spacing();
            Center(106.f);
            if (button("Remove", {106.f, 0.f})) SKSE::GetTaskInterface()->AddTask(Reset);
        }
#endif

        void Gameplay()
        {
            auto startOn = remoteAutoPower.load();
            auto startMuted = remoteStartMuted.load();
            if (checkbox && checkbox("Other players' TVs start on", &startOn)) {
                remoteAutoPower = startOn;
                SaveSetting(L"Gameplay", L"RemoteTVsStartOn", startOn);
            }
            if (checkbox && checkbox("Other players' TVs start muted", &startMuted)) {
                remoteStartMuted = startMuted;
                SaveSetting(L"Gameplay", L"RemoteTVsStartMuted", startMuted);
            }
        }

        void Settings()
        {
            auto automaticDepth = Surface::AutomaticSceneDepth();
            if (checkbox && checkbox("Auto-detect reverse Z", &automaticDepth)) {
                Surface::SetAutomaticSceneDepth(automaticDepth);
                SaveDepthSettings();
            }
            auto depthSampling = Surface::SceneDepthSampling();
            if (checkbox && checkbox("Experimental scene depth sampling", &depthSampling)) {
                Surface::SetSceneDepthSampling(depthSampling);
                SaveDepthSettings();
            }
            if (depthSampling) {
                auto reverseDepth = Surface::ReverseSampledDepth();
                if (checkbox && checkbox("Force reverse Z for scene depth", &reverseDepth)) {
                    Surface::SetReverseSampledDepth(reverseDepth);
                    SaveDepthSettings();
                }
            }
            auto blockAds = Browser::AdBlocking();
            if (checkbox && checkbox("Skip and hide ads", &blockAds))
                Browser::SetAdBlocking(blockAds);
            auto enabled = debug.load();
            if (checkbox && checkbox("Detailed logging", &enabled)) {
                ApplyLogging(enabled);
                SaveSetting(L"Diagnostics", L"DetailedLogging", enabled);
            }
            const auto status = Browser::Status();
            if (text) text(status.c_str(), nullptr);
            if (button("Start browser", {})) Browser::Start();
        }

        void Translations() {}

        void Host()
        {
            const auto snapshot = OnlineTV::ReadControllerMenu();
            if (text) text(SkyBridge::Get() ? "SkyBridge 1.0 SDK available" : "SkyBridge 1.0 SDK unavailable", nullptr);
            const auto target = "Target: " + snapshot.target;
            if (text) text(target.c_str(), nullptr);
            if (!snapshot.session) {
                if (text) text("Place your TV to grant video control.", nullptr);
                return;
            }
            if (snapshot.targetWaiting && text) text("Target has not announced SkyTV over SkyBridge yet.", nullptr);
            if (snapshot.targetToken && button(snapshot.targetRebind ? "Confirm returning controller" : "Allow video control", {}))
                OnlineTV::QueueControllerChange(snapshot.session, snapshot.targetToken, true, snapshot.targetActor);
            if (text) text("Authorized controllers (up to 4)", nullptr);
            for (const auto& entry : snapshot.authorized) {
                const auto state = entry.online ? (entry.confirmed ? "confirmed" : "waiting for confirmation") : "offline";
                const auto label = std::format("{} ({})", entry.name, state);
                if (text) text(label.c_str(), nullptr);
                const auto remove = std::format("Revoke {}##{:08X}", entry.name, entry.token);
                if (button(remove.c_str(), {})) OnlineTV::QueueControllerChange(snapshot.session, entry.token, false);
            }
            if (text) text("Nearby SkyTV players", nullptr);
            for (const auto& entry : snapshot.nearby) {
                const auto label = std::format("{} {}##{:08X}", entry.rebind ? "Confirm return of" : "Allow", entry.name, entry.actor);
                if (button(label.c_str(), {})) OnlineTV::QueueControllerChange(snapshot.session, entry.token, true, entry.actor);
            }
        }

        void Register()
        {
            auto module = GetModuleHandleW(L"SKSEMenuFramework.dll");
            if (!module) {
                SKSE::log::error("SkyTV: SKSE Menu Framework is not installed");
                return;
            }
            const auto add = reinterpret_cast<void (*)(const char*, void (*)())>(GetProcAddress(module, "AddSectionItem"));
            button = reinterpret_cast<decltype(button)>(GetProcAddress(module, "igButton"));
            checkbox = reinterpret_cast<decltype(checkbox)>(GetProcAddress(module, "igCheckbox"));
            text = reinterpret_cast<decltype(text)>(GetProcAddress(module, "igTextUnformatted"));
            frameworkOpen = reinterpret_cast<decltype(frameworkOpen)>(GetProcAddress(module, "IsAnyBlockingWindowOpened"));
            if (!add || !button) {
                SKSE::log::error("SkyTV: SKSE Menu Framework has no compatible exports");
                return;
            }
            available = reinterpret_cast<decltype(available)>(GetProcAddress(module, "igGetContentRegionAvail"));
            cursorX = reinterpret_cast<decltype(cursorX)>(GetProcAddress(module, "igGetCursorPosX"));
            setCursorX = reinterpret_cast<decltype(setCursorX)>(GetProcAddress(module, "igSetCursorPosX"));
            sameLine = reinterpret_cast<decltype(sameLine)>(GetProcAddress(module, "igSameLine"));
            spacing = reinterpret_cast<decltype(spacing)>(GetProcAddress(module, "igSpacing"));
            itemMin = reinterpret_cast<decltype(itemMin)>(GetProcAddress(module, "igGetItemRectMin"));
            drawList = reinterpret_cast<decltype(drawList)>(GetProcAddress(module, "igGetWindowDrawList"));
            rectFill = reinterpret_cast<decltype(rectFill)>(GetProcAddress(module, "ImDrawList_AddRectFilled"));
            add("SkyTV/Gameplay", Gameplay);
#if !SKY_GUEST_BUILD
            add("SkyTV/TVs", TVs);
#endif
            add("SkyTV/Hosts", Host);
            add("SkyTV/Settings", Settings);
            add("SkyTV/Translations", Translations);
        }
    }

    void Message(SKSE::MessagingInterface::Message* message)
    {
        static Input input;
        switch (message->type) {
        case SKSE::MessagingInterface::kDataLoaded:
            OnlineTV::ConnectBridge();
            Menu::Register();
            InputTypingHook::Install(&input);
            RE::BSInputDeviceManager::GetSingleton()->PrependEventSink(&input);
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
        case SKSE::MessagingInterface::kNewGame:
            OnlineTV::Reset();
            Reset();
            break;
        default: break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SKSE::AllocTrampoline(64);
    spdlog::set_level(spdlog::level::off);
    if (const auto directory = SKSE::log::log_directory()) {
        const auto path = *directory / "SkyTV.log";
        auto sink = std::make_shared<DiagnosticSink>(path);
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("SkyTV", sink));
    }
    LoadDepthSettings();
    SKSE::log::info("SkyTV 0.4.0");
    return SKSE::GetMessagingInterface()->RegisterListener(Message);
}


