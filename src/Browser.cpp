#include "Browser.h"

#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_parser.h"
#include "include/cef_task.h"
#include "include/cef_version.h"
#include <fstream>
#include <TlHelp32.h>
#include <functional>
#include <imm.h>

namespace Browser
{
    namespace
    {
        struct PageState
        {
            std::mutex mutex;
            std::optional<Frame> frame;
            std::atomic_bool hideAd{};
            Playback playback;
            std::optional<Playback> playbackAction;
            Crop crop;
            std::string link;
            bool userNavigation{};
            std::string status = "CEF stopped";
            std::atomic_bool editing{}, requested{}, audible{}, fullQuality{true};
            std::atomic_bool browserCreated{}, mainFrameLoaded{}, firstPaint{};
            std::atomic_uint64_t requestedGeneration{};
            CefRefPtr<CefBrowser> browser; // Access only on the CEF UI thread.
        };
        std::array<PageState, SlotCount> pages;
        thread_local unsigned slot{};
        std::atomic_bool started{}, initialized{}, ads{true};
        PageState& Page() { return pages[slot]; }
        int ViewWidth() { return Page().fullQuality ? Width : Width / 2; }
        int ViewHeight() { return Page().fullQuality ? Height : Height / 2; }
        constexpr auto home = "https://www.youtube.com/";

        void SetStatus(std::string value)
        {
            SKSE::log::info("SkyTV CEF: {}", value);
            std::scoped_lock lock(Page().mutex);
            Page().status = std::move(value);
        }

        bool YouTubeUrl(std::string_view url)
        {
            if (!url.starts_with("https://")) return false;
            const auto end = url.find_first_of("/?#", 8);
            auto host = std::string(url.substr(8, end == std::string_view::npos ? end : end - 8));
            for (auto& c : host) if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
            return host == "youtube.com" || host == "www.youtube.com" || host == "m.youtube.com" ||
                host == "youtu.be" || host == "consent.youtube.com" || host == "www.youtube-nocookie.com";
        }

#include "BrowserPage.inc"

        unsigned Modifiers()
        {
            return (GetKeyState(VK_SHIFT) < 0 ? EVENTFLAG_SHIFT_DOWN : 0) |
                (GetKeyState(VK_CONTROL) < 0 ? EVENTFLAG_CONTROL_DOWN : 0) |
                (GetKeyState(VK_MENU) < 0 ? EVENTFLAG_ALT_DOWN : 0);
        }

        bool AdUrl(const CefString& input)
        {
            CefURLParts parts;
            if (!CefParseURL(input, parts)) return false;
            const auto host = CefString(&parts.host).ToString();
            const auto path = CefString(&parts.path).ToString();
            return host == "doubleclick.net" || host.ends_with(".doubleclick.net") ||
                host == "googlesyndication.com" || host.ends_with(".googlesyndication.com") ||
                (host == "www.youtube.com" && (path.starts_with("/pagead/") || path == "/api/stats/ads"));
        }

        bool AllowedNavigation(const std::string& url)
        {
            if (url == "about:blank") return true;
            if (!YouTubeUrl(url)) return false;
            CefURLParts parts;
            if (!CefParseURL(url, parts)) return false;
            const auto path = CefString(&parts.path).ToString();
            return path != "/redirect" && path != "/aclk" && path != "/api/stats/ads" &&
                path != "/pagead" && !path.starts_with("/pagead/");
        }

        class Client final : public CefClient, public CefLifeSpanHandler, public CefRenderHandler,
            public CefDisplayHandler, public CefLoadHandler, public CefRequestHandler,
            public CefResourceRequestHandler, public CefContextMenuHandler
        {
        public:
            explicit Client(unsigned index) : index_(index) {}
            CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
            CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
            CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
            CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
            CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
            CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }

            void OnAfterCreated(CefRefPtr<CefBrowser> instance) override
            {
                UseSlot page(index_);
                Page().browser = instance;
                Page().browserCreated = true;
                SKSE::log::info("SkyTV CEF startup: off-screen browser created, id={}", instance->GetIdentifier());
                const auto host = Page().browser->GetHost();
                host->SetAudioMuted(!Page().audible);
                host->SetWindowlessFrameRate(Page().fullQuality ? 30 : 15);
                host->SetFocus(true);
                SetStatus("CEF ready");
            }

            bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString&,
                const CefString&, CefLifeSpanHandler::WindowOpenDisposition, bool, const CefPopupFeatures&, CefWindowInfo&,
                CefRefPtr<CefClient>&, CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override
            {
                return true;
            }

            void OnBeforeClose(CefRefPtr<CefBrowser> instance) override
            {
                UseSlot page(index_);
                if (!Page().browser || !Page().browser->IsSame(instance)) return;
                Page().browser = nullptr;
                Page().browserCreated = Page().requested = false;
                Page().editing = false;
                SetStatus("CEF closed");
            }

            void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override
            {
                UseSlot page(index_);
                rect = CefRect(0, 0, ViewWidth(), ViewHeight());
            }

            void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&,
                const void* data, int width, int height) override
            {
                UseSlot page(index_);
                if (Page().hideAd && ads) return;
                if (type != PET_VIEW || !data || width != ViewWidth() || height != ViewHeight()) return;
                if (!Page().firstPaint.exchange(true))
                    SKSE::log::info("SkyTV CEF startup: first usable video frame {}x{}", width, height);
                Frame next{static_cast<unsigned>(width), static_cast<unsigned>(height), {}};
                const auto* pixels = static_cast<const unsigned char*>(data);
                next.pixels.assign(pixels, pixels + width * height * 4);
                std::scoped_lock lock(Page().mutex);
                Page().frame = std::move(next);
            }

            bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> target,
                CefRefPtr<CefRequest> request, bool userGesture, bool) override
            {
                UseSlot page(index_);
                const auto url = request->GetURL().ToString();
                if (!target->IsMain()) return AdUrl(request->GetURL()) || (userGesture && !AllowedNavigation(url));
                if (!AllowedNavigation(url)) {
                    SKSE::log::debug("SkyTV CEF: blocked navigation outside the player");
                    return true;
                }
                Page().editing = false;
                Page().userNavigation = Page().userNavigation || userGesture;
                std::scoped_lock lock(Page().mutex);
                Page().crop = {};
                Page().link.clear();
                return false;
            }

            bool OnOpenURLFromTab(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                const CefString& url, CefRequestHandler::WindowOpenDisposition, bool) override
            {
                UseSlot page(index_);
                if (Page().browser && AllowedNavigation(url.ToString()) && url != "about:blank") Page().browser->GetMainFrame()->LoadURL(url);
                return true;
            }

            CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(CefRefPtr<CefBrowser>,
                CefRefPtr<CefFrame>, CefRefPtr<CefRequest>, bool, bool, const CefString&, bool&) override
            {
                return this;
            }

            ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                CefRefPtr<CefRequest> request, CefRefPtr<CefCallback>) override
            {
                return ads && AdUrl(request->GetURL()) ? RV_CANCEL : RV_CONTINUE;
            }

            void OnProtocolExecution(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                CefRefPtr<CefRequest>, bool& allowOsExecution) override
            {
                allowOsExecution = false;
                SKSE::log::debug("SkyTV CEF: blocked external protocol");
            }

            void OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                CefRefPtr<CefContextMenuParams>, CefRefPtr<CefMenuModel> model) override
            {
                model->Clear();
            }

            void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> target,
                ErrorCode code, const CefString& message, const CefString&) override
            {
                UseSlot page(index_);
                if (target->IsMain() && code != ERR_ABORTED)
                    SKSE::log::error("SkyTV CEF: main frame load failed, code={} message={}", int(code), message.ToString());
            }

            void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus reason,
                int code, const CefString& message) override
            {
                UseSlot page(index_);
                SKSE::log::error("SkyTV CEF: renderer terminated, reason={} code={} message={}",
                    int(reason), code, message.ToString());
                SetStatus(std::format("CEF renderer stopped ({}); see SkyTV.log", code));
            }

            void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> target, int httpStatus) override
            {
                UseSlot page(index_);
                if (!target->IsMain()) return;
                Page().hideAd = false;
                if (!YouTubeUrl(target->GetURL().ToString())) return;
                if (!Page().mainFrameLoaded.exchange(true))
                    SKSE::log::info("SkyTV CEF startup: main YouTube frame loaded, HTTP {}", httpStatus);
                std::string script = pageScript;
                constexpr std::string_view token = "__SKYTV_AD_FILTER__";
                script.replace(script.find(token), token.size(), ads ? "true" : "false");
                if (std::exchange(Page().userNavigation, false))
                    script += ";globalThis.__skytvSelectOnPlay?.()";
                target->ExecuteJavaScript(script, target->GetURL(), 0);
            }

            bool OnConsoleMessage(CefRefPtr<CefBrowser> instance, cef_log_severity_t,
                const CefString& message, const CefString&, int) override
            {
                UseSlot page(index_);
                const auto text = message.ToString();
                if (!text.starts_with("SkyTV:") || text.size() > 4096) return false;
                Json::CharReaderBuilder builder;
                const std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
                Json::Value report;
                if (!reader->parse(text.data() + 6, text.data() + text.size(), &report, nullptr) || !report.isObject())
                    return true;
                if (report["hideAd"].isBool()) {
                    Page().hideAd = report["hideAd"].asBool();
                } else if (report["skipAd"].isObject() && ads) {
                    const auto& point = report["skipAd"];
                    if (point["x"].isNumeric() && point["y"].isNumeric()) {
                        const auto x = point["x"].asDouble(), y = point["y"].asDouble();
                        if (x >= 0 && x < Width && y >= 0 && y < Height) {
                            CefMouseEvent event;
                            event.x = static_cast<int>(x);
                            event.y = static_cast<int>(y);
                            instance->GetHost()->SendMouseClickEvent(event, MBT_LEFT, false, 1);
                            instance->GetHost()->SendMouseClickEvent(event, MBT_LEFT, true, 1);
                        }
                    }
                } else if (report.isMember("crop")) {
                    const auto& v = report["crop"];
                    Crop next;
                    if (v.isArray() && v.size() == 4 &&
                        v[0].isNumeric() && v[1].isNumeric() && v[2].isNumeric() && v[3].isNumeric()) {
                        const Crop candidate{v[0].asFloat(), v[1].asFloat(), v[2].asFloat(), v[3].asFloat()};
                        if (candidate.left >= 0 && candidate.top >= 0 && candidate.right <= 1 && candidate.bottom <= 1 &&
                            candidate.right - candidate.left > .025f && candidate.bottom - candidate.top > .025f)
                            next = candidate;
                    }
                    std::scoped_lock lock(Page().mutex);
                    Page().crop = next;
                } else if (report["sync"].isString() && report["position"].isNumeric() &&
                    report["paused"].isBool() && report["ready"].isBool()) {
                    std::scoped_lock lock(Page().mutex);
                    Page().playback = {report["sync"].asString(), report["position"].asDouble(),
                        report["paused"].asBool(), report["ready"].asBool(), report["fullscreen"].isBool() && report["fullscreen"].asBool()};
                    if (report["action"].isBool() && report["action"].asBool()) Page().playbackAction = Page().playback;
                } else if (report["media"].isString()) {
                    SKSE::log::debug("SkyTV CEF media: {}", report["media"].asString());
                } else if (report["editing"].isBool()) {
                    Page().editing = report["editing"].asBool();
                    std::scoped_lock lock(Page().mutex);
                    if (report["link"].isString()) Page().link = report["link"].asString();
                }
                return true;
            }

        private:
            unsigned index_;
            IMPLEMENT_REFCOUNTING(Client);
        };

        class BrowserTask final : public CefTask
        {
        public:
            explicit BrowserTask(std::function<void(CefBrowser&)> callback) :
                callback_(std::move(callback)), index_(slot), generation_(Page().requestedGeneration.load()) {}
            void Execute() override
            {
                UseSlot page(index_);
                if (generation_ == Page().requestedGeneration && Page().browser) callback_(*Page().browser);
            }

        private:
            std::function<void(CefBrowser&)> callback_;
            unsigned index_;
            std::uint64_t generation_;
            IMPLEMENT_REFCOUNTING(BrowserTask);
        };

        void OnUI(std::function<void(CefBrowser&)> callback)
        {
            if (!initialized) return;
            CefPostTask(TID_UI, new BrowserTask(std::move(callback)));
        }

        class StartupCheck final : public CefTask
        {
        public:
            void Execute() override
            {
                SKSE::log::info("SkyTV CEF startup: milestone check, browserCreated={} mainFrameLoaded={} firstPaint={}",
                    Page().browserCreated.load(), Page().mainFrameLoaded.load(), Page().firstPaint.load());
            }

        private:
            IMPLEMENT_REFCOUNTING(StartupCheck);
        };

        class BrowserApp final : public CefApp
        {
        public:
            explicit BrowserApp(bool elevated) : elevated_(elevated) {}

            void OnBeforeCommandLineProcessing(const CefString& processType, CefRefPtr<CefCommandLine> commandLine) override
            {
                if (processType.empty()) {
                    if (elevated_)
                        commandLine->AppendSwitch("do-not-de-elevate");
                    SKSE::log::info("SkyTV CEF startup: browser command-line callback reached, do-not-de-elevate={}",
                        commandLine->HasSwitch("do-not-de-elevate"));
                }
                commandLine->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
            }

        private:
            bool elevated_;
            IMPLEMENT_REFCOUNTING(BrowserApp);
        };

        std::filesystem::path CreateProfile()
        {
            std::error_code error;
            const auto name = L"SkyTV-CEF-" + std::to_wstring(GetCurrentProcessId()) +
                L"-" + std::to_wstring(GetTickCount64());
            const auto temp = std::filesystem::temp_directory_path(error);
            if (!error) {
                const auto profile = temp / name;
                if (std::filesystem::create_directory(profile, error)) return profile;
                SKSE::log::warn("SkyTV CEF: failed to create temporary profile (error {})", error.value());
            } else {
                SKSE::log::warn("SkyTV CEF: temporary directory unavailable (error {})", error.value());
            }
            if (const auto logs = SKSE::log::log_directory()) {
                const auto profile = *logs / name;
                if (std::filesystem::create_directory(profile, error)) {
                    SKSE::log::info("SkyTV CEF: using the SKSE log directory for the browser profile");
                    return profile;
                }
                SKSE::log::error("SkyTV CEF: fallback profile creation failed (error {})", error.value());
            }
            return {};
        }

        void LogStartupProcesses(const char* stage)
        {
            const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snapshot == INVALID_HANDLE_VALUE) {
                SKSE::log::warn("SkyTV CEF startup: process snapshot failed at {} (Win32 {})", stage, GetLastError());
                return;
            }
            PROCESSENTRY32W process{};
            process.dwSize = sizeof(process);
            for (BOOL found = Process32FirstW(snapshot, &process); found; found = Process32NextW(snapshot, &process)) {
                const bool game = _wcsicmp(process.szExeFile, L"SkyrimSE.exe") == 0;
                if (!game && _wcsicmp(process.szExeFile, L"SkyTVCEFProcess.exe") != 0) continue;
                SKSE::log::info("SkyTV CEF startup: {} saw {} PID={} parent={}", stage,
                    game ? "SkyrimSE.exe" : "SkyTVCEFProcess.exe", process.th32ProcessID, process.th32ParentProcessID);
            }
            CloseHandle(snapshot);
        }

        bool ReadProcessElevation()
        {
            HANDLE token{};
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
                SKSE::log::warn("SkyTV CEF: cannot inspect game token (Win32 {})", GetLastError());
                return false;
            }
            TOKEN_ELEVATION elevation{};
            DWORD elevationBytes{};
            if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &elevationBytes)) {
                TOKEN_ELEVATION_TYPE type{};
                DWORD typeBytes{};
                const bool hasType = GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &typeBytes) != FALSE;
                SKSE::log::info("SkyTV CEF: game PID={} tokenElevated={} elevationType={}",
                    GetCurrentProcessId(), elevation.TokenIsElevated != 0, hasType ? static_cast<unsigned>(type) : 0u);
            } else {
                SKSE::log::warn("SkyTV CEF: cannot read game token elevation (Win32 {})", GetLastError());
            }
            CloseHandle(token);
            return elevation.TokenIsElevated != 0;
        }

        void CreatePage(unsigned index)
        {
            UseSlot page(index);
            if (Page().browserCreated.exchange(true)) return;
            CefWindowInfo window;
            window.SetAsWindowless(nullptr);
            CefBrowserSettings config;
            config.windowless_frame_rate = Page().fullQuality ? 30 : 15;
            if (!CefBrowserHost::CreateBrowser(window, new Client(index), index == 0 ? home : "about:blank",
                config, nullptr, nullptr)) {
                Page().browserCreated = false;
                Page().requested = false;
                SetStatus("Failed to create off-screen browser");
            }
        }

        void Initialize()
        {
            UseSlot ownerPage(0);
            HMODULE module{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&Initialize), &module);
            wchar_t path[32768]{};
            if (!module || !GetModuleFileNameW(module, path, std::size(path))) {
                SetStatus("SkyTV path unavailable");
                started = false;
                return;
            }
            const bool elevated = ReadProcessElevation();
            const auto runtime = std::filesystem::path(path).parent_path() / L"SkyTVCEF";
            SKSE::log::info("SkyTV CEF: checking runtime at {}", runtime.string());
            constexpr std::array required{"libcef.dll", "chrome_elf.dll", "SkyTVCEFProcess.exe",
                "icudtl.dat", "resources.pak", "chrome_100_percent.pak",
                "v8_context_snapshot.bin", "locales/en-US.pak"};
            bool incomplete = false;
            for (const auto* name : required) {
                std::error_code error;
                const auto bytes = std::filesystem::file_size(runtime / name, error);
                std::ifstream input(runtime / name, std::ios::binary);
                char firstByte{};
                if (error || bytes == 0 || !input.get(firstByte)) {
                    SKSE::log::error("SkyTV CEF: required file empty or unreadable: {} (filesystem error {})", name, error.value());
                    incomplete = true;
                } else SKSE::log::info("SkyTV CEF: runtime file {} ({} bytes)", name, bytes);
            }
            if (incomplete) {
                SetStatus("Incomplete CEF runtime (see SkyTV.log)");
                started = false;
                return;
            }
            const auto profile = CreateProfile();
            if (profile.empty()) {
                SetStatus("Cannot create CEF profile (see SkyTV.log)");
                started = false;
                return;
            }
            const auto version = REL::Module::get().version();
            const auto addressFile = std::filesystem::path("Data/SKSE/Plugins") /
                std::format("{}-{}.bin", REL::Module::IsAE() ? "versionlib" : "version", version.string("-"));
            std::error_code diagnosticError;
            const auto directory = std::filesystem::current_path(diagnosticError);
            const auto addressBytes = std::filesystem::file_size(addressFile, diagnosticError);
            SKSE::log::info("SkyTV CEF: game PID={} cwd={} Address Library={} readable={} bytes={}",
                GetCurrentProcessId(), directory.string(), addressFile.string(), !diagnosticError,
                diagnosticError ? 0 : addressBytes);
            const auto libcef = LoadLibraryExW((runtime / L"libcef.dll").c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!libcef) {
                const auto error = GetLastError();
                SKSE::log::error("SkyTV CEF startup: LoadLibraryExW failed (Win32 {})", error);
                SetStatus(std::format("CEF runtime unavailable (Win32 {})", error));
                started = false;
                return;
            }
            SKSE::log::info("SkyTV CEF: loaded libcef.dll; initializing browser process");
            if (const auto address = GetProcAddress(libcef, "cef_version_info")) {
                const auto versionInfo = reinterpret_cast<int (*)(int)>(address);
                SKSE::log::info("SkyTV CEF startup: loaded CEF {}.{}.{}, DLL built for {}.{}.{}",
                    versionInfo(0), versionInfo(1), versionInfo(2), CEF_VERSION_MAJOR, CEF_VERSION_MINOR, CEF_VERSION_PATCH);
            } else {
                SKSE::log::warn("SkyTV CEF startup: loaded runtime does not export cef_version_info");
            }
            CefMainArgs args(GetModuleHandleW(nullptr));
            CefSettings settings;
            settings.windowless_rendering_enabled = true;
            settings.multi_threaded_message_loop = true;
            settings.no_sandbox = true;
            CefString(&settings.root_cache_path) = profile.wstring();
            settings.command_line_args_disabled = true;
            settings.log_severity = LOGSEVERITY_DISABLE;

            CefString(&settings.browser_subprocess_path) = (runtime / L"SkyTVCEFProcess.exe").wstring();
            CefString(&settings.resources_dir_path) = runtime.wstring();
            CefString(&settings.locales_dir_path) = (runtime / L"locales").wstring();
            SKSE::log::info("SkyTV CEF: entering CefInitialize, helper={} profile={}",
                (runtime / L"SkyTVCEFProcess.exe").string(), profile.string());
            LogStartupProcesses("before CefInitialize");
            const auto initStarted = GetTickCount64();
            if (!CefInitialize(args, settings, new BrowserApp(elevated), nullptr)) {
                const auto code = CefGetExitCode();
                LogStartupProcesses("after failed CefInitialize");
                SKSE::log::error("SkyTV CEF startup: CefInitialize returned false, code={} elapsedMs={}",
                    code, GetTickCount64() - initStarted);
                if (code == CEF_RESULT_CODE_NORMAL_EXIT_AUTO_DE_ELEVATED) {
                    SKSE::log::error("SkyTV CEF: Chromium requested an automatic non-elevated relaunch (code 38)");
                    SetStatus("CEF requested a relaunch (38). Close both Skyrim processes and try a non-elevated launch.");
                } else {
                    SetStatus(std::format("Failed to initialize CEF (exit code {}; enable Detailed logging and see SkyTV.log)", code));
                }
                return;
            }
            SKSE::log::info("SkyTV CEF: initialization succeeded in {} ms; creating off-screen browser",
                GetTickCount64() - initStarted);
            initialized = true;
            for (unsigned index = 0; index < SlotCount; ++index) {
                UseSlot page(index);
                if (Page().requested) CreatePage(index);
            }
            CefPostDelayedTask(TID_UI, new StartupCheck, 10000);
        }
    }

    UseSlot::UseSlot(unsigned index) : previous_(slot) { slot = index; }
    UseSlot::~UseSlot() { slot = previous_; }

    void Start()
    {
        Page().requested = true;
        if (!started.exchange(true)) SKSE::GetTaskInterface()->AddTask(Initialize);
        else if (initialized) CreatePage(slot);
    }

    void SetPresentation(unsigned index, bool audible, bool fullQuality)
    {
        UseSlot page(index);
        const auto muteChanged = Page().audible.exchange(audible) != audible;
        const auto sizeChanged = Page().fullQuality.exchange(fullQuality) != fullQuality;
        if (!muteChanged && !sizeChanged) return;
        OnUI([sizeChanged](CefBrowser& instance) {
            auto host = instance.GetHost();
            host->SetAudioMuted(!Page().audible);
            if (sizeChanged) {
                host->SetWindowlessFrameRate(Page().fullQuality ? 30 : 15);
                host->WasResized();
            }
        });
    }

    void Suspend(unsigned index)
    {
        UseSlot page(index);
        Page().audible = false;
        ++Page().requestedGeneration;
        {
            std::scoped_lock lock(Page().mutex);
            Page().frame.reset();
            Page().playback = {};
            Page().playbackAction.reset();
            Page().crop = {};
            Page().editing = false;
        }
        OnUI([](CefBrowser& instance) {
            instance.GetHost()->SetAudioMuted(true);
            instance.GetMainFrame()->LoadURL("about:blank");
        });
    }

    bool AdBlocking() { return ads; }

    void SetAdBlocking(bool enabled)
    {
        ads = enabled;
        Json::Value params;
        params["expression"] = enabled ? "globalThis.__skytvSetAdFilter?.(true)" : "globalThis.__skytvSetAdFilter?.(false)";
        for (unsigned index = 0; index < SlotCount; ++index) {
            UseSlot page(index);
            Request("Runtime.evaluate", params);
        }
    }

    void Request(std::string method, Json::Value params)
    {
        OnUI([method = std::move(method), params = std::move(params)](CefBrowser& instance) {
            const auto target = instance.GetMainFrame();
            const auto host = instance.GetHost();
            if (method == "Runtime.evaluate") {
                target->ExecuteJavaScript(params["expression"].asString(), target->GetURL(), 0);
            } else if (method == "Page.reload") {
                instance.Reload();
            } else if (method == "Page.navigate" && YouTubeUrl(params["url"].asString())) {
                const auto url = params["url"].asString();
                if (target->GetURL().ToString() != url) {
                    Page().userNavigation = params["user"].asBool();
                    if (Page().userNavigation && !Page().audible) host->SetAudioMuted(true);
                    target->LoadURL(url);
                }
            } else if (method == "Input.insertText") {
                host->ImeCommitText(params["text"].asString(), CefRange::InvalidRange(), 0);
            }
        });
    }

    Playback CurrentPlayback()
    {
        std::scoped_lock lock(Page().mutex);
        return Page().playback;
    }

    std::optional<Playback> TakePlaybackAction()
    {
        std::scoped_lock lock(Page().mutex);
        return std::exchange(Page().playbackAction, std::nullopt);
    }

    void Navigate(std::string url, bool user)
    {
        const auto first = url.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return;
        url = url.substr(first, url.find_last_not_of(" \t\r\n") - first + 1);
        if (!url.starts_with("https://") && url.find(' ') == std::string::npos &&
            url.find_first_of(":\\\\") == std::string::npos && YouTubeUrl("https://" + url)) {
            url = "https://" + url;
        }
        if (!YouTubeUrl(url)) {
            std::string query;
            for (unsigned char c : url) {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) query += c;
                else query += std::format("%{:02X}", c);
            }
            url = "https://www.youtube.com/results?search_query=" + query;
        }
        Json::Value params;
        params["url"] = std::move(url);
        params["user"] = user;
        Request("Page.navigate", params);
    }


    Crop CurrentCrop()
    {
        std::scoped_lock lock(Page().mutex);
        return Page().crop;
    }

    void Mouse(const char* type, int x, int y, int buttons, int button, int delta, int clicks)
    {
        const auto bounds = CurrentCrop();
        CefMouseEvent event;
        const auto width = ViewWidth(), height = ViewHeight();
        event.x = std::clamp(static_cast<int>((bounds.left + x / float(Width) * (bounds.right - bounds.left)) * width), 0, width - 1);
        event.y = std::clamp(static_cast<int>((bounds.top + y / float(Height) * (bounds.bottom - bounds.top)) * height), 0, height - 1);
        event.modifiers = Modifiers() | (buttons & 1 ? EVENTFLAG_LEFT_MOUSE_BUTTON : 0) |
            (buttons & 2 ? EVENTFLAG_RIGHT_MOUSE_BUTTON : 0);
        OnUI([event, kind = std::string(type), button, delta, clicks](CefBrowser& instance) {
            const auto host = instance.GetHost();
            if (kind == "mouseMoved") host->SendMouseMoveEvent(event, false);
            else if (kind == "mouseWheel") host->SendMouseWheelEvent(event, 0, -delta);
            else if (button) {
                host->SetFocus(true);
                host->SendMouseClickEvent(event, button == 1 ? MBT_LEFT : MBT_RIGHT, kind == "mouseReleased", clicks);
            }
        });
    }

    void Key(UINT message, WPARAM key, LPARAM flags, HWND window)
    {
        if (message == WM_IME_COMPOSITION) {
            if (!(flags & GCS_RESULTSTR)) return;
            const auto context = ImmGetContext(window);
            if (!context) return;
            const auto size = ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
            std::wstring value;
            if (size > 0) {
                value.resize(size / sizeof(wchar_t));
                ImmGetCompositionStringW(context, GCS_RESULTSTR, value.data(), size);
            }
            ImmReleaseContext(window, context);
            if (!value.empty()) OnUI([value = std::move(value)](CefBrowser& instance) {
                instance.GetHost()->ImeCommitText(value, CefRange::InvalidRange(), 0);
            });
            return;
        }
        CefKeyEvent event;
        event.type = message == WM_CHAR ? KEYEVENT_CHAR :
            (message == WM_KEYUP || message == WM_SYSKEYUP ? KEYEVENT_KEYUP : KEYEVENT_RAWKEYDOWN);
        event.windows_key_code = static_cast<int>(key);
        event.native_key_code = static_cast<int>(flags);
        event.modifiers = Modifiers();
        event.is_system_key = message == WM_SYSKEYUP || message == WM_SYSKEYDOWN;
        if (message == WM_CHAR) event.character = event.unmodified_character = static_cast<char16_t>(key);
        OnUI([event](CefBrowser& instance) { instance.GetHost()->SendKeyEvent(event); });
    }

    std::optional<Frame> ReadFrame()
    {
        std::scoped_lock lock(Page().mutex);
        return std::exchange(Page().frame, std::nullopt);
    }

    std::string Status() { std::scoped_lock lock(Page().mutex); return Page().status; }
    std::string ContextLink() { std::scoped_lock lock(Page().mutex); return Page().link; }
    bool Editing() { return Page().editing; }
}

