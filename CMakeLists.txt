cmake_minimum_required(VERSION 3.21)
project(LuzLink CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "LuzLink is x64 only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # no VC++ redist needed

# LuzHook: its SDK headers and import library. Default: the luzhook repository next to this one, built.
set(LUZHOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../luzhook" CACHE PATH "LuzHook repository (sdk/inc, build/Release/LuzHook.lib)")
set(LUZHOOK_LIB "${LUZHOOK_DIR}/build/Release/LuzHook.lib" CACHE FILEPATH "LuzHook.lib")
if(NOT EXISTS "${LUZHOOK_DIR}/sdk/inc/main.h")
  message(FATAL_ERROR "LuzHook SDK not found in ${LUZHOOK_DIR}/sdk/inc (set LUZHOOK_DIR)")
endif()

# luzlink-core: everything that needs no game (state, wire format, interpolation, recordings). Tested offline.
add_library(luzlink-core STATIC
  core/src/story.cpp
  core/src/mission.cpp
  core/src/dialogue.cpp
  core/src/entities.cpp
  core/src/wire.cpp
  core/src/animation.cpp
  core/src/interp.cpp
  core/src/recording.cpp
  core/src/simnet.cpp
  core/src/link.cpp
  core/src/udp.cpp
  core/src/crypto.cpp
  core/src/events.cpp core/src/compat.cpp core/src/roles.cpp core/src/pacer.cpp core/src/diag.cpp core/src/body.cpp core/src/vitals.cpp core/src/appearance.cpp core/src/population.cpp core/src/wanted.cpp core/src/worldprops.cpp core/src/explosions.cpp core/src/worldstate.cpp core/src/streaming.cpp core/src/vehicles.cpp core/src/vehdetail.cpp core/src/vehowner.cpp core/src/comms.cpp core/src/weapons.cpp core/src/aim.cpp core/src/throwables.cpp core/src/damage.cpp core/src/downed.cpp core/src/invite.cpp core/src/nat.cpp core/src/portmap.cpp core/src/connect.cpp core/src/robbery.cpp core/src/economy.cpp core/src/shops.cpp core/src/storycoop.cpp core/src/presence.cpp core/src/discord.cpp core/src/discord_pipe.cpp core/src/presentation.cpp core/src/speech.cpp core/src/resync.cpp core/src/companion.cpp core/src/perf.cpp core/src/preflight.cpp core/src/interaction.cpp core/src/mapui.cpp core/src/phonetrade.cpp core/src/viewport.cpp core/src/room.cpp core/src/friendnet.cpp)
target_include_directories(luzlink-core PUBLIC core/include)
target_compile_definitions(luzlink-core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(luzlink-core PUBLIC ws2_32 iphlpapi bcrypt crypt32)
target_compile_options(luzlink-core PRIVATE /W4)

add_executable(coretest tests/coretest.cpp)
target_link_libraries(coretest PRIVATE luzlink-core)
target_compile_options(coretest PRIVATE /W4)

# fakepeer: a second player without a second PC. Joins the game over UDP and echoes you back beside you, or plays a
# recording (tools/fakepeer.cpp).
add_executable(fakepeer tools/fakepeer.cpp)
target_link_libraries(fakepeer PRIVATE luzlink-core)
target_compile_options(fakepeer PRIVATE /W4)

# luzui: the Luz card's look and pieces, from LuzHook's luz/src (as Luz and LuzMenu draw), for the co-op card.
set(LUZ_SRC "${LUZHOOK_DIR}/luz/src")
if(NOT EXISTS "${LUZ_SRC}/ui/kit.cpp")
  message(FATAL_ERROR "luzui not found in ${LUZ_SRC} (set LUZHOOK_DIR)")
endif()
add_library(luzlink-luzui STATIC
  ${LUZ_SRC}/core/mods.cpp ${LUZ_SRC}/core/json.cpp ${LUZ_SRC}/core/manifest.cpp ${LUZ_SRC}/core/state.cpp
  ${LUZ_SRC}/ui/overlay.cpp ${LUZ_SRC}/ui/neon.cpp ${LUZ_SRC}/ui/kit.cpp ${LUZ_SRC}/ui/cardlock.cpp
  ${LUZ_SRC}/ui/icons.cpp ${LUZ_SRC}/ui/visuals.cpp ${LUZ_SRC}/ui/glass.cpp ${LUZ_SRC}/ui/wordmark.cpp)
target_include_directories(luzlink-luzui PUBLIC ${LUZ_SRC})
target_compile_definitions(luzlink-luzui PUBLIC NOMINMAX PRIVATE UNICODE _UNICODE)
target_compile_options(luzlink-luzui PRIVATE /utf-8 /W3)
target_link_libraries(luzlink-luzui PUBLIC d3d11 dxgi d2d1 dwrite dcomp dxguid windowscodecs ole32 winmm dwmapi windowsapp CoreMessaging)

# LuzLink.asi: the plugin LuzHook loads from mods\Luz.
if(EXISTS "${LUZHOOK_LIB}")
  add_library(LuzLink SHARED plugin/main.cpp plugin/gestures.cpp plugin/game.cpp plugin/ghost.cpp plugin/skycam.cpp plugin/body.cpp plugin/appearance.cpp plugin/card.cpp plugin/notify.cpp plugin/modlist.cpp plugin/card_comms.cpp plugin/card_mapui.cpp plugin/card_phonetrade.cpp)
  set_source_files_properties(plugin/card.cpp plugin/notify.cpp plugin/modlist.cpp plugin/card_comms.cpp plugin/card_mapui.cpp plugin/card_phonetrade.cpp PROPERTIES COMPILE_DEFINITIONS "UNICODE;_UNICODE")
  target_sources(LuzLink PRIVATE plugin/shared.cpp plugin/wanted.cpp plugin/worldprops.cpp plugin/explosions.cpp plugin/worldstate.cpp plugin/streaming.cpp plugin/vehicles.cpp plugin/vehdetail.cpp plugin/vehowner.cpp plugin/comms.cpp plugin/gunplay.cpp plugin/damage.cpp plugin/downed.cpp plugin/meeting.cpp plugin/robbery.cpp plugin/economy.cpp plugin/shops.cpp plugin/mission.cpp plugin/storycoop.cpp plugin/dialogue.cpp plugin/presence.cpp plugin/presentation.cpp plugin/discord_rpc.cpp plugin/interaction.cpp plugin/mapui.cpp plugin/phonetrade.cpp plugin/preflight.cpp plugin/viewport_proj.cpp plugin/gxt_hook.cpp plugin/rooms.cpp plugin/selftest.cpp)
  set_target_properties(LuzLink PROPERTIES SUFFIX ".asi")
  target_link_options(LuzLink PRIVATE /MAP)  # LuzLink.map: names the place a FAULT line gives
  target_include_directories(LuzLink PRIVATE "${LUZHOOK_DIR}/sdk/inc" "${LUZHOOK_DIR}/data/lists" plugin)
  target_link_libraries(LuzLink PRIVATE luzlink-core luzlink-luzui "${LUZHOOK_LIB}")
  if(EXISTS "${LUZHOOK_DIR}/build/Release/minhook.lib" AND EXISTS "${LUZHOOK_DIR}/build/_deps/minhook-src/include/MinHook.h")
    target_include_directories(LuzLink PRIVATE "${LUZHOOK_DIR}/build/_deps/minhook-src/include")
    target_link_libraries(LuzLink PRIVATE "${LUZHOOK_DIR}/build/Release/minhook.lib")
    target_compile_definitions(LuzLink PRIVATE LUZLINK_HAS_MINHOOK=1)
  endif()
  target_compile_options(LuzLink PRIVATE /W4 /EHa /utf-8)
  install(TARGETS LuzLink RUNTIME DESTINATION mods/Luz)
  install(FILES manifests/LuzLink.luz.json DESTINATION mods/Luz)
else()
  message(WARNING "LuzHook.lib not found (${LUZHOOK_LIB}): build LuzHook first; only luzlink-core and coretest are built")
endif()
