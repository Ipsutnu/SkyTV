cmake_minimum_required(VERSION 3.23)
project(SkyTV VERSION 0.4.0 LANGUAGES C CXX)
set(CEF_ROOT "" CACHE PATH "Extracted CEF Windows x64 standard binary distribution")
if(NOT EXISTS "${CEF_ROOT}/cmake/FindCEF.cmake" OR
   NOT EXISTS "${CEF_ROOT}/Release/libcef.lib")
    message(FATAL_ERROR "Set CEF_ROOT to the CEF Windows x64 standard SDK (include, cmake, Release, Resources).")
endif()
list(APPEND CMAKE_MODULE_PATH "${CEF_ROOT}/cmake")
set(CEF_RUNTIME_LIBRARY_FLAG "/MD" CACHE STRING "Match the SKSE plugin MSVC runtime" FORCE)
find_package(CEF REQUIRED)
add_subdirectory("${CEF_LIBCEF_DLL_WRAPPER_PATH}" cef-wrapper)
add_executable(SkyTVCEFProcess WIN32 src/CEFProcess.cpp)
target_include_directories(SkyTVCEFProcess PRIVATE "${CEF_ROOT}")
target_compile_features(SkyTVCEFProcess PRIVATE cxx_std_20)
target_compile_definitions(SkyTVCEFProcess PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(SkyTVCEFProcess PRIVATE /Zc:preprocessor)
target_link_libraries(SkyTVCEFProcess PRIVATE libcef_dll_wrapper "${CEF_ROOT}/Release/libcef.lib" ${CEF_STANDARD_LIBS})
set_property(TARGET SkyTVCEFProcess PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

set(SKYTV_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../WheelWheel" CACHE PATH "WheelWheel checkout with Release dependencies")
set(COMMONLIB "${SKYTV_DEPS}/lib/commonlibsse-ng")
set(DEPS "${SKYTV_DEPS}/build/release/vcpkg_installed/x64-windows-static-md")
set(IMGUI "${SKYTV_DEPS}/external/imgui")
add_library(CommonLibSSE::CommonLibSSE STATIC IMPORTED)
set_target_properties(CommonLibSSE::CommonLibSSE PROPERTIES
    IMPORTED_LOCATION "${SKYTV_DEPS}/build/release/lib/commonlibsse-ng/Release/CommonLibSSE.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${COMMONLIB}/include;${COMMONLIB}/extern/openvr/headers;${DEPS}/include;${DEPS}/include/directxtk")
include("${COMMONLIB}/cmake/CommonLibSSE.cmake")
add_commonlibsse_plugin(SkyTV USE_ADDRESS_LIBRARY SOURCES
    src/Plugin.cpp src/Browser.cpp src/Surface.cpp
    "${IMGUI}/imgui.cpp" "${IMGUI}/imgui_draw.cpp"
    "${IMGUI}/imgui_widgets.cpp" "${IMGUI}/imgui_tables.cpp"
    "${IMGUI}/backends/imgui_impl_dx11.cpp")
target_compile_features(SkyTV PRIVATE cxx_std_23)
target_include_directories(SkyTV PRIVATE "${IMGUI}" "${CEF_ROOT}")
target_compile_options(SkyTV PRIVATE /Zc:preprocessor /utf-8)
target_compile_definitions(SkyTV PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
    ENABLE_SKYRIM_SE=1 ENABLE_SKYRIM_AE=1 ENABLE_SKYRIM_VR=1 HAS_SKYRIM_MULTI_TARGETING=1
    SKSE_SUPPORT_PATCH_SAFETY=1 SPDLOG_COMPILED_LIB SPDLOG_FMT_EXTERNAL)
target_link_libraries(SkyTV PRIVATE
    "${DEPS}/lib/spdlog.lib" "${DEPS}/lib/fmt.lib" "${DEPS}/lib/DirectXTK.lib"
    "${DEPS}/lib/jsoncpp.lib" "${COMMONLIB}/extern/openvr/lib/win64/openvr_api.lib"
    d3d11 dxgi d3dcompiler bcrypt dbghelp version ole32 shell32 comctl32 imm32 delayimp
    libcef_dll_wrapper "${CEF_ROOT}/Release/libcef.lib" ${CEF_STANDARD_LIBS})
target_link_options(SkyTV PRIVATE "/DELAYLOAD:libcef.dll")
target_precompile_headers(SkyTV PRIVATE src/PCH.h)
install(TARGETS SkyTV RUNTIME DESTINATION SKSE/Plugins)

install(TARGETS SkyTVCEFProcess RUNTIME DESTINATION SKSE/Plugins/SkyTVCEF)
install(DIRECTORY "${CEF_ROOT}/Release/" "${CEF_ROOT}/Resources/"
    DESTINATION SKSE/Plugins/SkyTVCEF
    PATTERN "*.lib" EXCLUDE PATTERN "*.pdb" EXCLUDE PATTERN "*.exp" EXCLUDE
    PATTERN "cefclient.exe" EXCLUDE PATTERN "cefsimple.exe" EXCLUDE PATTERN "ceftests.exe" EXCLUDE)
install(FILES "${CEF_ROOT}/LICENSE.txt" DESTINATION SKSE/Plugins/SkyTVCEF)

option(SKY_GUEST_BUILD "Build the SkyTV Guest variant without TV placement" OFF)
target_compile_definitions(SkyTV PRIVATE SKY_GUEST_BUILD=$<BOOL:${SKY_GUEST_BUILD}>)
