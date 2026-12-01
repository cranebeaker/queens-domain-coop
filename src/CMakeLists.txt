# Knights' Domain (internal codename QD Coop) build.
# Configure (release flavour, the default):  cmake -S src -B build -G "Visual Studio 17 2022" -A x64
# Configure (dev flavour):                   cmake -S src -B build-dev -G "Visual Studio 17 2022" -A x64 -DQD_DEV_BUILD=ON
# Build:                                     cmake --build build --config Release
cmake_minimum_required(VERSION 3.25)
project(QDCoop LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(QD_ROOT    ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(QD_VENDOR  ${QD_ROOT}/vendor)
set(QD_SDK     ${QD_ROOT}/sdk/CppSDK CACHE PATH "Folder with the game's C++ SDK headers (not part of this repository)")

# build flavour. OFF = public release (no ~ console, no dev commands, no UDP transport, no -qdcoop-* switches,
# Steam ownership check enforced). ON = developer build (everything enabled). Passed to the code as QD_DEV=1/0.
option(QD_DEV_BUILD "Developer build (~ console, dev commands, UDP transport, -qdcoop-* switches)" OFF)
if (QD_DEV_BUILD)
    set(QD_DEV_VALUE 1)
    message(STATUS "Knights' Domain: DEV build (QD_DEV=1)")
else()
    set(QD_DEV_VALUE 0)
    message(STATUS "Knights' Domain: RELEASE build (QD_DEV=0)")
endif()

add_compile_options(/utf-8 /MP /bigobj /permissive- /Zi)
add_link_options(/DEBUG /OPT:REF /OPT:ICF)   # PDBs for crash triage; not shipped
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
# Warnings: the mod's own targets get QD_WARNINGS (qd_mod_warnings below); vendored code builds with /W0.
set(QD_WARNINGS /W3 /wd4244 /wd4267 /wd4018)
function(qd_mod_warnings target)
    target_compile_options(${target} PRIVATE ${QD_WARNINGS})
endfunction()
function(qd_vendor_warnings target)
    target_compile_options(${target} PRIVATE /W0)
endfunction()

# Unit tests (the net tests below). ON by default in the dev flavour; a release configure can turn them on too.
option(QD_BUILD_TESTS "Build the unit test executables" ${QD_DEV_BUILD})

# The mod looks the engine addresses up at run time (qdcoop/core/EngineOffsets.cpp) and writes them into the SDK's
# Offsets table, so that table has to consist of variables. See "Building" in README.md.
if (EXISTS ${QD_SDK}/SDK/Basic.hpp)
    file(STRINGS ${QD_SDK}/SDK/Basic.hpp QD_SDK_CONST_OFFSETS REGEX "constexpr int32 GObjects")
    if (QD_SDK_CONST_OFFSETS)
        message(FATAL_ERROR "SDK/Basic.hpp still declares the Offsets as constexpr. Make them variables first: see \"Building\" in README.md.")
    endif()
else()
    message(FATAL_ERROR "No SDK headers at ${QD_SDK}. Pass -DQD_SDK=<folder that contains SDK.hpp>.")
endif()

# ---------- third party ----------
add_library(minhook STATIC
    ${QD_VENDOR}/minhook/src/buffer.c ${QD_VENDOR}/minhook/src/hook.c ${QD_VENDOR}/minhook/src/trampoline.c
    ${QD_VENDOR}/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${QD_VENDOR}/minhook/include)
qd_vendor_warnings(minhook)

set(IMGUI ${QD_VENDOR}/imgui)
add_library(imgui STATIC
    ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
    ${IMGUI}/backends/imgui_impl_dx11.cpp ${IMGUI}/backends/imgui_impl_win32.cpp)
target_include_directories(imgui PUBLIC ${IMGUI} ${IMGUI}/backends)
# d3dcompiler.lib of the Windows 10/11 SDK is the import library of d3dcompiler_47.dll (shipped with Windows 10+).
target_link_libraries(imgui PUBLIC d3d11 dxgi d3dcompiler)
qd_vendor_warnings(imgui)

# ---------- net: no SDK, no game dependency ----------
file(GLOB QD_NET_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/qdcoop/net/*.cpp)

# Net library linked into the mod DLL. Release flavour: UdpTransport.cpp is not even compiled (Session.cpp does not
# reference it when QD_DEV=0, so a stray reference would be a link error instead of a silent dev feature).
set(QD_NET_MOD_SRC ${QD_NET_SRC})
if (NOT QD_DEV_BUILD)
    list(FILTER QD_NET_MOD_SRC EXCLUDE REGEX "/qdcoop/net/UdpTransport\\.cpp$")
endif()
add_library(qdcoop_net STATIC ${QD_NET_MOD_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/qdcoop/core/Log.cpp)
target_include_directories(qdcoop_net PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${QD_VENDOR})
target_compile_definitions(qdcoop_net PUBLIC QD_DEV=${QD_DEV_VALUE})
qd_mod_warnings(qdcoop_net)
if (QD_DEV_BUILD)
    target_link_libraries(qdcoop_net PUBLIC ws2_32)
endif()

# The net unit tests drive two Sessions over the UDP loopback transport, so they always link a dev-flavour copy of
# the net library (in the dev flavour that is qdcoop_net itself).
file(GLOB QD_NET_TEST_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/net/*.cpp)
if (QD_BUILD_TESTS AND QD_NET_TEST_SRC)
    if (QD_DEV_BUILD)
        set(QD_NET_TEST_LIB qdcoop_net)
    else()
        add_library(qdcoop_net_devtest STATIC ${QD_NET_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/qdcoop/core/Log.cpp)
        target_include_directories(qdcoop_net_devtest PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${QD_VENDOR})
        target_compile_definitions(qdcoop_net_devtest PUBLIC QD_DEV=1)
        target_link_libraries(qdcoop_net_devtest PUBLIC ws2_32)
        qd_mod_warnings(qdcoop_net_devtest)
        set(QD_NET_TEST_LIB qdcoop_net_devtest)
    endif()
    add_executable(qdnet_tests ${QD_NET_TEST_SRC})
    target_link_libraries(qdnet_tests PRIVATE ${QD_NET_TEST_LIB})
    qd_mod_warnings(qdnet_tests)
endif()

# ---------- main mod DLL ----------
file(GLOB_RECURSE QD_MOD_SRC CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/qdcoop/*.cpp)
list(FILTER QD_MOD_SRC EXCLUDE REGEX "/qdcoop/net/|/qdcoop/core/Log\\.cpp$")
if (NOT QD_DEV_BUILD)
    # dev command file / ~ console commands and the M0 smoke test are not part of the release.
    list(FILTER QD_MOD_SRC EXCLUDE REGEX "/qdcoop/debug/(DevCommands|SmokeTest)\\.cpp$")
endif()
option(QD_EXCLUDE_ENEMY_SYNC "Temporarily leave enemy sync out of the build" OFF)
if (QD_EXCLUDE_ENEMY_SYNC)
    list(FILTER QD_MOD_SRC EXCLUDE REGEX "/sync/(EnemySync|Rules|Summon|EnemyBootstrap|HazardSync|BossSync)")
endif()
# SDK translation units actually used (append when new SDK functions are called)
include(${CMAKE_CURRENT_SOURCE_DIR}/sdk_units.cmake OPTIONAL)
add_library(QDCoop SHARED ${QD_MOD_SRC} ${QD_SDK_UNITS})
# the mod DLL ships as KnightsDomain\KnightsDomain.dll (the target keeps its internal name).
set_target_properties(QDCoop PROPERTIES OUTPUT_NAME KnightsDomain)
target_include_directories(QDCoop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${QD_VENDOR} ${QD_SDK})
target_compile_definitions(QDCoop PRIVATE QD_DEV=${QD_DEV_VALUE})
qd_mod_warnings(QDCoop)
target_compile_options(QDCoop PRIVATE /wd4005)   # the SDK's Basic.hpp defines WIN32_LEAN_AND_MEAN without a guard
# The big SDK headers almost every file of the mod includes, compiled once. A precompiled header is the first thing
# every translation unit sees, which is also what the SDK include-order rule asks for (SDK before qdcoop headers: see
# the top of qdcoop/sync/GameQueries.cpp; core/Unreal.h's forward declarations must not be the first FName MSVC sees).
option(QD_PCH "Precompile the SDK headers for the mod DLL" ON)
if (QD_PCH)
    target_precompile_headers(QDCoop PRIVATE
        ${QD_SDK}/SDK/Basic.hpp ${QD_SDK}/SDK/CoreUObject_classes.hpp ${QD_SDK}/SDK/Engine_classes.hpp)
endif()
# wintrust + crypt32: Authenticode check of steam_api64.dll (core/Ownership.cpp).
target_link_libraries(QDCoop PRIVATE qdcoop_net minhook imgui wintrust crypt32 winhttp bcrypt)
# voice chat (qdcoop/voice, ported from the Fallout co-op project): Opus 1.4 (vendor/opus, BSD-3-Clause) + Windows audio (WASAPI).
include(${QD_VENDOR}/opus/CMakeLists.txt)
target_include_directories(QDCoop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/qdcoop/voice)
target_link_libraries(QDCoop PRIVATE nvcoop_opus ole32 avrt)

# ---------- xinput1_3 proxy loader ----------
file(GLOB QD_PROXY_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/proxy/*.cpp ${CMAKE_CURRENT_SOURCE_DIR}/proxy/*.def)
if (QD_PROXY_SRC)
    add_library(xinput1_3 SHARED ${QD_PROXY_SRC})
    set_target_properties(xinput1_3 PROPERTIES OUTPUT_NAME xinput1_3)
    target_compile_definitions(xinput1_3 PRIVATE QD_DEV=${QD_DEV_VALUE})
    qd_mod_warnings(xinput1_3)
endif()

# ---------- motion math tests ----------
file(GLOB QD_MOTION_TEST_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/motion/*.cpp)
if (QD_MOTION_TEST_SRC)
    add_executable(qdmotion_tests ${QD_MOTION_TEST_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/qdcoop/sync/AttackMotion.cpp)
    target_include_directories(qdmotion_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(qdmotion_tests PRIVATE QD_DEV=${QD_DEV_VALUE})
    qd_mod_warnings(qdmotion_tests)
endif()
