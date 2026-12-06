# SkyTV

SkyTV is a Windows x64 SKSE plugin that adds in-world TVs to Skyrim SE/AE and plays YouTube through Chromium Embedded Framework (CEF). Nearby players can share playback through SkyBridge and PlayerHub.

## Requirements

- Skyrim Special Edition or Anniversary Edition on Windows x64. The current build targets the existing AE 1.6.1170 setup.
- SKSE64 and Address Library matching your Skyrim runtime.
- SKSE Menu Framework for the in-game menus.
- A compatible PlayerHub installation with its pose API for shared TVs. Every participant needs SkyBridge 1.0.0 and a SkyTV build targeting its SDK.

## Using a TV

1. Open SKSE Menu Framework and go to SkyTV > TVs. Select a model, a size preset or Manual, then close the menu.
2. Aim and press Activate to place the TV. During placement, scroll rotates, Shift+scroll tilts, Ctrl+scroll adjusts height and Q+scroll changes scale. Manual uses the top-left, top-right, bottom-right and bottom-left corners in that order.
3. Aim at the screen and press Activate to enter TV mode. Use the reticle as a cursor. Left-click interacts, right-click opens the context menu and Ctrl+L opens a YouTube link or search. Click a text field to type.
4. F toggles the fitted view, N toggles mute, + and - adjust volume, Q powers off, and Esc leaves TV mode. Crouch and press Activate while aiming at your own TV to remove it.

The fitted view is local. The YouTube player's fullscreen state is part of shared playback.

## Sharing

Enable SkyBridge and connect both Skyrim clients through PlayerHub. SkyTV registers channel 12 as skybridge.private.skytv, including during passive listening. Place a TV to announce it. An inactive bridge can wake on deliberate placement if wake-on-send is enabled. A player nearby can use Activate on the shared TV to start viewing it. Use SkyTV > Hosts to grant control. Each participant uses their own CEF instance and the bridge exchanges playback state.

## Diagnostics

SkyTV > Settings provides Detailed logging. Look for SkyTV.log in your SKSE log directory. The SkyBridge menu has separate diagnostics for discovery and message traffic. Report the Skyrim runtime and whether Community Shaders or Frame Generation was enabled along with any issue.

## Build from source

This checkout contains SkyTV source, including the SkyBridge 1.0.0 client header. Obtain the release assets separately for gameplay.

- Use Visual Studio 2022 with the Desktop development with C++ workload, and CMake 3.23 or newer.
- Extract the CEF **158.0.6+g23f1736+chromium-158.0.8127.89 Windows x64 Standard** distribution. Set `CEF_ROOT` to the directory containing `cmake`, `include`, `Release` and `Resources`.
- Set `SKYTV_DEPS` to a prepared WheelWheel dependency checkout. CMake expects CommonLibSSE-NG under `lib/commonlibsse-ng`, ImGui under `external/imgui`, the CommonLibSSE release library under `build/release/lib/commonlibsse-ng/Release`, and vcpkg's `x64-windows-static-md` dependencies under `build/release/vcpkg_installed`. These include spdlog, fmt, DirectXTK and JsonCpp.

```powershell
cmake -S . -B build/host -G "Visual Studio 17 2022" -A x64 -DCEF_ROOT="D:/SDK/cef" -DSKYTV_DEPS="D:/src/WheelWheel"
cmake --build build/host --config Release
cmake --install build/host --config Release --prefix build/install-host
```

For Guest, use a separate build directory and add `-DSKY_GUEST_BUILD=ON`. The install step stages the SkyTV plugin, the CEF helper and the CEF runtime. Install SkyBridge 1.0.0 separately for multiplayer. For modeled TVs, use the SkyTV release's `SkyTVModels.esp`, meshes and textures together.

## Credits and licenses

See [TV asset credits](Licenses/TV-Assets-Credits.md) for all ten original creators, the Skyrim conversions and their CC BY 4.0 attribution. `Licenses/` also contains the dependency notices, CEF license and the SkyBridge SDK release license.
