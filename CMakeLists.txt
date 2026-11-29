cmake_minimum_required(VERSION 3.16)
project(aztec LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(AZTEC_SANITIZERS "Instrument independent builds with ASan and UBSan" OFF)
if(AZTEC_SANITIZERS)
  if(MSVC OR NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "AZTEC_SANITIZERS requires GCC or Clang")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  # Check standard-library container bounds even when optimized sanitizer builds
  # cannot instrument an inlined access to a constexpr array.
  add_compile_definitions(_GLIBCXX_ASSERTIONS)
  add_link_options(-fsanitize=address,undefined)
endif()

function(aztec_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra)
  endif()
endfunction()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_library(aztec_core
  src/core/savegame.cpp src/core/archive.cpp src/core/sprite.cpp src/core/palette.cpp src/core/map.cpp src/core/ini.cpp
  src/core/ugi.cpp src/core/script.cpp src/core/visfile.cpp src/core/userfiles.cpp src/core/audio.cpp src/core/mp.cpp src/core/sprite_alpha.cpp src/core/mapfiles.cpp src/core/text.cpp src/core/strbase.cpp)
target_include_directories(aztec_core PUBLIC src)
aztec_warnings(aztec_core)

# Prefer vendor/vcpkg/Homebrew config packages; fall back to pkg-config on Unix.
find_package(SDL2 2.0.18 QUIET CONFIG)
if(NOT TARGET SDL2::SDL2)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET GLOBAL sdl2>=2.0.18)
  add_library(SDL2::SDL2 ALIAS PkgConfig::SDL2)
endif()
find_package(Threads REQUIRED)
add_executable(aztec_view src/app/view.cpp)
# The legacy viewer still uses the SDL2/ include prefix and SDL's main wrapper.
get_target_property(AZTEC_SDL2_INCLUDES SDL2::SDL2 INTERFACE_INCLUDE_DIRECTORIES)
find_path(AZTEC_SDL2_PREFIX SDL2/SDL.h
  HINTS ${SDL2_INCLUDE_DIRS} ${AZTEC_SDL2_INCLUDES}
  PATH_SUFFIXES ..)
if(AZTEC_SDL2_PREFIX)
  target_include_directories(aztec_view PRIVATE "${AZTEC_SDL2_PREFIX}")
endif()
if(TARGET SDL2::SDL2main)
  target_link_libraries(aztec_view PRIVATE SDL2::SDL2main)
endif()
target_link_libraries(aztec_view PRIVATE aztec_core SDL2::SDL2)

enable_testing()
add_executable(test_formats tests/test_formats.cpp)
target_link_libraries(test_formats aztec_core)
add_test(NAME formats COMMAND test_formats ${CMAKE_SOURCE_DIR}/game)

# ---- clean C++20 engine (src/engine): loads the original data files, no recompiled code
add_library(aztec_engine_lib
  src/engine/save_import.cpp
  src/engine/assets/game_data.cpp src/engine/assets/mission.cpp src/engine/assets/skirmish.cpp src/engine/assets/anim_provider.cpp src/engine/assets/daylight.cpp
  src/engine/platform/input.cpp src/engine/platform/window.cpp
  src/engine/world/world.cpp src/engine/world/camera.cpp src/engine/world/type_info.cpp
  src/engine/sim/simulation.cpp src/engine/sim/commands.cpp src/engine/sim/savegame.cpp src/engine/sim/rules.cpp src/engine/sim/game_sim.cpp src/engine/sim/unit_tactics.cpp src/engine/sim/transport.cpp src/engine/sim/script_runner.cpp src/engine/sim/ai.cpp src/engine/ai/planner.cpp
  src/engine/render/atlas.cpp src/engine/render/sprite_store.cpp src/engine/render/font.cpp
  src/engine/render/png.cpp src/engine/render/fog.cpp src/engine/render/scene_renderer.cpp
  src/engine/ui/cursor.cpp src/engine/ui/panel.cpp src/engine/ui/names.cpp src/engine/ui/selection_ui.cpp src/engine/ui/commands_ui.cpp src/engine/ui/frontend.cpp src/engine/ui/campaign.cpp src/engine/ui/minimap.cpp src/engine/ui/hud.cpp
  src/engine/app/options.cpp src/engine/audio/mixer.cpp src/engine/audio/audio_system.cpp src/engine/audio/scene_audio.cpp src/engine/app/playtest.cpp src/engine/app/sheet.cpp src/engine/app/engine.cpp src/engine/app/headless.cpp)
target_compile_features(aztec_engine_lib PUBLIC cxx_std_20)
target_include_directories(aztec_engine_lib PUBLIC src)
aztec_warnings(aztec_engine_lib)
target_link_libraries(aztec_engine_lib PUBLIC aztec_core aztec_path SDL2::SDL2 Threads::Threads)
target_compile_definitions(aztec_engine_lib PUBLIC SDL_MAIN_HANDLED)
add_executable(aztec_engine src/engine/app/main.cpp)
target_link_libraries(aztec_engine aztec_engine_lib)

# Independent two-peer lockstep, with UDP transport on POSIX hosts.
add_library(aztec_net src/engine/net/lockstep.cpp)
target_link_libraries(aztec_net PUBLIC aztec_engine_lib)
aztec_warnings(aztec_net)
add_executable(test_lockstep tests/test_lockstep.cpp)
target_link_libraries(test_lockstep aztec_net)
add_test(NAME lockstep COMMAND test_lockstep)
set_tests_properties(lockstep PROPERTIES LABELS "unit;network" TIMEOUT 20)
if(UNIX)
  target_sources(aztec_net PRIVATE src/engine/net/udp.cpp)
  add_executable(lockstep_peer tests/lockstep_peer.cpp)
  target_link_libraries(lockstep_peer aztec_net)
endif()

add_executable(aztec_map_viewer src/tools_viewer/main.cpp)
target_link_libraries(aztec_map_viewer aztec_engine_lib)
aztec_warnings(aztec_map_viewer)
add_executable(test_engine tests/test_engine.cpp)
target_link_libraries(test_engine aztec_engine_lib)
add_test(NAME engine COMMAND test_engine ${CMAKE_SOURCE_DIR}/game)

add_executable(test_combat tests/test_combat.cpp)
target_link_libraries(test_combat PRIVATE aztec_engine_lib)
aztec_warnings(test_combat)
add_test(NAME combat_unit COMMAND test_combat)
set_tests_properties(combat_unit PROPERTIES LABELS "unit")

add_executable(test_descriptor_use tests/test_descriptor_use.cpp)
target_link_libraries(test_descriptor_use PRIVATE aztec_engine_lib)
aztec_warnings(test_descriptor_use)
add_test(NAME descriptor_use COMMAND test_descriptor_use)
set_tests_properties(descriptor_use PROPERTIES LABELS "unit")

# ---- static recompilation runtime: needs generated C from tools/ghidra_scripts/LiftAll.java
# cmake -DAZTEC_GEN_DIR=work/gen ..   (generated code is derived from the user's own Aztec.exe; never commit it)
set(AZTEC_GEN_DIR "" CACHE PATH "Directory with gen_*.c produced by LiftAll.java")
if(AZTEC_GEN_DIR)
  file(GLOB AZTEC_GEN_SRC ${AZTEC_GEN_DIR}/gen_*.c)
  add_executable(aztec_recomp runtime/main.c runtime/core.c runtime/win32.c runtime/backend.c
                 runtime/ddraw.c runtime/dsound.c runtime/dinput.c runtime/directx.c runtime/video.c runtime/settings.c runtime/overlay.c runtime/dbg.c runtime/winsock.c runtime/kernels.c runtime/oracle.c runtime/l0_observer.c runtime/pathlog.c ${AZTEC_GEN_SRC})
  set_source_files_properties(${AZTEC_GEN_DIR}/gen_069.c PROPERTIES COMPILE_DEFINITIONS "f_0043d120=f_0043d120_orig")
  set_source_files_properties(${AZTEC_GEN_DIR}/gen_117.c PROPERTIES COMPILE_DEFINITIONS "f_0046c470=f_0046c470_orig")
  if(NOT AZTEC_NO_NATIVE_KERNELS)
    set_source_files_properties(${AZTEC_GEN_DIR}/gen_135.c ${AZTEC_GEN_DIR}/gen_136.c PROPERTIES COMPILE_DEFINITIONS "f_004805e2=f_004805e2_orig;f_00480a36=f_00480a36_orig")
  endif()
  target_include_directories(aztec_recomp PRIVATE runtime ${AZTEC_GEN_DIR})
  target_compile_options(aztec_recomp PRIVATE -O2 -fno-strict-aliasing -w)
  target_link_libraries(aztec_recomp SDL2::SDL2 m pthread)
endif()
option(AZTEC_HEAPDEBUG "Check guest heap for overlapping/invalid blocks" OFF)
if(AZTEC_GEN_DIR AND AZTEC_HEAPDEBUG)
  target_compile_definitions(aztec_recomp PRIVATE RT_HEAPDEBUG)
endif()
option(AZTEC_TRACE_CALLS "Count guest function entries (RT_CALLS_FILE, default calls.txt)" OFF)
if(AZTEC_GEN_DIR AND AZTEC_TRACE_CALLS)
  target_compile_definitions(aztec_recomp PRIVATE RT_TRACE_CALLS)
endif()

# ---- deterministic pathfinding / movement module (src/engine/sim/path): no dependencies
add_library(aztec_path src/engine/sim/path/navgrid.cpp src/engine/sim/path/flowfield.cpp src/engine/sim/path/astar.cpp src/engine/sim/path/courses.cpp
  src/engine/sim/path/mover.cpp src/engine/sim/path/wave.cpp src/engine/sim/path/wave_mover.cpp)
target_include_directories(aztec_path PUBLIC src)
target_compile_features(aztec_path PUBLIC cxx_std_20)
aztec_warnings(aztec_path)
add_executable(test_path tests/test_path.cpp)
target_link_libraries(test_path aztec_path)
add_test(NAME path COMMAND test_path)
add_executable(test_wave tests/test_wave.cpp)
target_link_libraries(test_wave aztec_path)
add_test(NAME wave COMMAND test_wave)
set_tests_properties(wave PROPERTIES LABELS "unit")
add_executable(path_bench tools/path_bench.cpp)
target_link_libraries(path_bench aztec_path)
add_executable(formation_probe tools/formation_probe.cpp)
target_link_libraries(formation_probe aztec_engine_lib)
aztec_warnings(formation_probe)
add_executable(test_unit_tactics tests/test_unit_tactics.cpp)
target_link_libraries(test_unit_tactics PRIVATE aztec_engine_lib)
target_compile_definitions(test_unit_tactics PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
aztec_warnings(test_unit_tactics)
add_test(NAME unit_tactics COMMAND test_unit_tactics)
set_tests_properties(unit_tactics PROPERTIES LABELS "unit")

add_executable(test_formation tests/test_formation.cpp)
target_link_libraries(test_formation aztec_engine_lib)
aztec_warnings(test_formation)
add_test(NAME formation COMMAND test_formation)
set_tests_properties(formation PROPERTIES LABELS "unit" TIMEOUT 20)
add_test(NAME path_bench_smoke COMMAND path_bench --smoke)
set_tests_properties(path_bench_smoke PROPERTIES LABELS "unit;benchmark" TIMEOUT 20)
find_package(Python3 COMPONENTS Interpreter)
add_executable(test_type_coverage tests/test_type_coverage.cpp)
target_link_libraries(test_type_coverage PRIVATE aztec_engine_lib)
aztec_warnings(test_type_coverage)
if(Python3_Interpreter_FOUND)
  add_test(NAME type_coverage COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_type_coverage.py $<TARGET_FILE:test_type_coverage>
    ${CMAKE_CURRENT_SOURCE_DIR}/docs/data)
  set_tests_properties(type_coverage PROPERTIES LABELS "unit" TIMEOUT 150)
  add_test(NAME formation_fit COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_formation_fit.py $<TARGET_FILE:formation_probe>)
  set_tests_properties(formation_fit PROPERTIES LABELS "unit" TIMEOUT 20)
  if(TARGET lockstep_peer)
    add_test(NAME lockstep_processes COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lockstep_processes.py $<TARGET_FILE:lockstep_peer>)
    set_tests_properties(lockstep_processes PROPERTIES LABELS "network" TIMEOUT 25 SKIP_RETURN_CODE 77)
  endif()
  add_test(NAME map_viewer COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_map_viewer.py $<TARGET_FILE:aztec_map_viewer>)
  set_tests_properties(map_viewer PROPERTIES LABELS "unit" TIMEOUT 20)
  add_test(NAME zpath_tools COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_zpath_tools.py $<TARGET_FILE:path_bench>)
  set_tests_properties(zpath_tools PROPERTIES LABELS "unit" TIMEOUT 20)
  add_test(NAME mission_smoke COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mission_smoke.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(mission_smoke PROPERTIES LABELS "unit" TIMEOUT 60)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")   # the playthrough runner isolates the game with unshare (Linux only)
    add_test(NAME playthrough COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_playthrough.py $<TARGET_FILE:aztec_engine>)
    set_tests_properties(playthrough PROPERTIES LABELS "unit" TIMEOUT 30)
  endif()
endif()

# ---- release test configuration (the path target above is already registered)
set(GAME_DIR "$ENV{GAME_DIR}" CACHE PATH "Local game installation for data-dependent tests")
# Keep the original game/ argument as a fallback for existing local setups.
# A configured cache value takes precedence; otherwise tests read GAME_DIR at run time.
if(GAME_DIR)
  set_tests_properties(formats engine PROPERTIES ENVIRONMENT "GAME_DIR=${GAME_DIR}")
endif()
set_tests_properties(formats engine PROPERTIES SKIP_RETURN_CODE 77 LABELS "game-data")
add_test(NAME engine_unit COMMAND test_engine --pure)
set_tests_properties(engine_unit path PROPERTIES LABELS "unit")
target_compile_definitions(test_engine PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_executable(test_ground_weapons tests/test_ground_weapons.cpp)
target_link_libraries(test_ground_weapons PRIVATE aztec_engine_lib)
target_compile_definitions(test_ground_weapons PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME ground_weapons COMMAND test_ground_weapons)
set_tests_properties(ground_weapons PROPERTIES LABELS "unit")

add_executable(test_towers_specials tests/test_towers_specials.cpp)
target_link_libraries(test_towers_specials PRIVATE aztec_engine_lib)
target_compile_definitions(test_towers_specials PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
aztec_warnings(test_towers_specials)
add_test(NAME towers_specials COMMAND test_towers_specials)
set_tests_properties(towers_specials PROPERTIES LABELS "unit")

# Synthetic malformed-input coverage, independent of user game files.
add_executable(test_fuzz tests/test_fuzz.cpp)
target_link_libraries(test_fuzz aztec_engine_lib)
add_test(NAME fuzz COMMAND test_fuzz)
set_tests_properties(fuzz PROPERTIES TIMEOUT 55 LABELS "unit")
if(AZTEC_SANITIZERS)
  # Exhaustive malformed-input mutations need more time with sanitizer instrumentation.
  set_tests_properties(fuzz PROPERTIES TIMEOUT 180)
endif()

add_executable(test_savegame tests/test_savegame.cpp)
target_link_libraries(test_savegame aztec_core)
add_test(NAME savegame COMMAND test_savegame)
set_tests_properties(savegame PROPERTIES LABELS "unit")

# Synthetic renderer integration controls, independent of installed resources.
add_executable(test_render_contracts tests/test_render_contracts.cpp)
target_link_libraries(test_render_contracts aztec_engine_lib)
target_compile_definitions(test_render_contracts PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME render_contracts COMMAND test_render_contracts)
set_tests_properties(render_contracts PROPERTIES LABELS "unit")
add_test(NAME animation_headless COMMAND test_render_contracts --headless)
set_tests_properties(animation_headless PROPERTIES LABELS "unit"
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
add_executable(test_render_states tests/test_render_states.cpp)
target_link_libraries(test_render_states aztec_engine_lib)
add_test(NAME render_states COMMAND test_render_states)
set_tests_properties(render_states PROPERTIES LABELS "unit"
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
if(Python3_Interpreter_FOUND)
  add_test(NAME testmaps_tools COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tests/test_testmaps.py $<TARGET_FILE:aztec_map_viewer>)
  set_tests_properties(testmaps_tools PROPERTIES LABELS "unit" TIMEOUT 180)
  add_test(NAME zspr_tools COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_zspr_tools.py)
  set_tests_properties(zspr_tools PROPERTIES LABELS "unit")
endif()

# Independent save format: malformed inputs, atomic replacement and replay rejection.
add_executable(test_engine_save tests/test_engine_save.cpp)
target_link_libraries(test_engine_save PRIVATE aztec_engine_lib)
add_test(NAME engine_save COMMAND test_engine_save)
set_tests_properties(engine_save PROPERTIES LABELS "unit" TIMEOUT 55)
if(Python3_Interpreter_FOUND)
  add_test(NAME engine_save_processes COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/test_engine_save_processes.py $<TARGET_FILE:test_engine_save>)
  set_tests_properties(engine_save_processes PROPERTIES LABELS "unit" TIMEOUT 100)
endif()

add_executable(test_profiles tests/test_profiles.cpp)
target_link_libraries(test_profiles PRIVATE aztec_engine_lib)
aztec_warnings(test_profiles)
if(Python3_Interpreter_FOUND)
  add_test(NAME play_profiles COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_profiles.py $<TARGET_FILE:test_profiles>)
  set_tests_properties(play_profiles PROPERTIES LABELS "unit")
endif()

add_executable(test_portability tests/test_portability.cpp)
target_link_libraries(test_portability PRIVATE aztec_engine_lib)
add_test(NAME portability COMMAND test_portability)
set_tests_properties(portability PROPERTIES LABELS "unit")
# Synthetic deterministic AI checks; twenty simulated minutes without renderer or game assets.
add_executable(test_ai tests/test_ai.cpp)
target_link_libraries(test_ai aztec_engine_lib)
target_compile_definitions(test_ai PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data"
  AZTEC_AI_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/tests/scenarios/ai_orders.scn"
  AZTEC_AI_ECONOMY_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/tests/scenarios/ai_economy.scn")
add_test(NAME ai_unit COMMAND test_ai)
add_test(NAME ai_skirmish COMMAND test_ai --smoke)
set_tests_properties(ai_unit PROPERTIES LABELS "unit")
set_tests_properties(ai_skirmish PROPERTIES LABELS "smoke" TIMEOUT 180
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")

add_executable(test_soak tests/test_soak.cpp)
target_link_libraries(test_soak PRIVATE aztec_engine_lib)
target_compile_definitions(test_soak PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
aztec_warnings(test_soak)
add_test(NAME soak_missions COMMAND test_soak --ticks 240)
add_test(NAME soak_skirmish COMMAND test_ai --soak 3600)
set_tests_properties(soak_missions soak_skirmish PROPERTIES LABELS "soak" TIMEOUT 180
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
if(Python3_Interpreter_FOUND)
  add_test(NAME soak_controls COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_soak.py)
  set_tests_properties(soak_controls PROPERTIES LABELS "unit;soak" TIMEOUT 20)
endif()

# Full-state save continuation uses generated rules, scripts and river worlds only.
add_executable(test_save_state tests/test_save_state.cpp)
target_link_libraries(test_save_state PRIVATE aztec_engine_lib)
aztec_warnings(test_save_state)
if(Python3_Interpreter_FOUND)
  add_test(NAME save_state_processes COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_SOURCE_DIR}/tests/test_save_state_processes.py $<TARGET_FILE:test_save_state>)
  set_tests_properties(save_state_processes PROPERTIES LABELS "unit" TIMEOUT 90)
  add_test(NAME save_roundtrip_controls COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_SOURCE_DIR}/tests/test_save_roundtrip.py)
  set_tests_properties(save_roundtrip_controls PROPERTIES LABELS "unit" TIMEOUT 20)
endif()

# Original-save adapter checks: synthetic stream plus optional private installation.
add_executable(aztec_save_probe tools/savegame/probe.cpp)
target_link_libraries(aztec_save_probe PRIVATE aztec_engine_lib)
aztec_warnings(aztec_save_probe)
add_executable(test_save_import tests/test_save_import.cpp)
target_link_libraries(test_save_import aztec_engine_lib)
add_test(NAME save_import COMMAND test_save_import)
set_tests_properties(save_import PROPERTIES LABELS "unit")
if(Python3_Interpreter_FOUND)
  add_test(NAME save_resume_controls COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_SOURCE_DIR}/tests/test_save_resume.py $<TARGET_FILE:test_save_import> $<TARGET_FILE:aztec_save_probe>)
  set_tests_properties(save_resume_controls PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME campaign_save_processes COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_SOURCE_DIR}/tests/test_campaign_save_processes.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(campaign_save_processes PROPERTIES LABELS "unit" TIMEOUT 45)
endif()
add_test(NAME save_import_private COMMAND test_save_import --private ${CMAKE_SOURCE_DIR}/game)
set_tests_properties(save_import_private PROPERTIES SKIP_RETURN_CODE 77 LABELS "game-data")
if(GAME_DIR)
  set_tests_properties(save_import_private PROPERTIES ENVIRONMENT "GAME_DIR=${GAME_DIR}")
endif()

# Synthetic audio banks; no SDL device or game installation required.
add_executable(test_audio tests/test_audio.cpp)
target_link_libraries(test_audio aztec_engine_lib)
target_compile_definitions(test_audio PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME audio_events COMMAND test_audio)
set_tests_properties(audio_events PROPERTIES LABELS "unit;audio")
add_executable(test_audio_trace tests/test_audio_trace.c)
aztec_warnings(test_audio_trace)
add_test(NAME audio_trace COMMAND test_audio_trace)
set_tests_properties(audio_trace PROPERTIES LABELS "unit;audio")
if(Python3_Interpreter_FOUND)
  add_test(NAME audio_parity COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_parity.py
    --engine-test $<TARGET_FILE:test_audio>)
  set_tests_properties(audio_parity PROPERTIES LABELS "unit;audio" TIMEOUT 20)
endif()

add_executable(test_interface_layout tests/test_interface_layout.cpp)
target_link_libraries(test_interface_layout PRIVATE aztec_engine_lib)
aztec_warnings(test_interface_layout)
add_test(NAME interface_layout COMMAND test_interface_layout)
set_tests_properties(interface_layout PROPERTIES LABELS "unit" TIMEOUT 30)

add_executable(test_campaign_ui tests/test_campaign_ui.cpp)
target_link_libraries(test_campaign_ui PRIVATE aztec_engine_lib)
aztec_warnings(test_campaign_ui)
target_compile_definitions(test_campaign_ui PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME campaign_ui COMMAND test_campaign_ui ${CMAKE_CURRENT_BINARY_DIR}/campaign-ui)
set_tests_properties(campaign_ui PROPERTIES LABELS "unit" TIMEOUT 30
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")

add_executable(test_campaign_flow tests/test_campaign_flow.cpp)
target_link_libraries(test_campaign_flow PRIVATE aztec_engine_lib)
aztec_warnings(test_campaign_flow)
target_compile_definitions(test_campaign_flow PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME campaign_flow COMMAND test_campaign_flow)
set_tests_properties(campaign_flow PROPERTIES LABELS "unit" TIMEOUT 30
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")

add_executable(test_skirmish tests/test_skirmish.cpp)
target_link_libraries(test_skirmish PRIVATE aztec_engine_lib)
aztec_warnings(test_skirmish)
target_compile_definitions(test_skirmish PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME custom_mission_skirmish COMMAND test_skirmish)
set_tests_properties(custom_mission_skirmish PROPERTIES LABELS "unit" TIMEOUT 30
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")

# Read-only campaign script inventory plus asset-independent trigger contracts.
add_executable(aztec_script_audit tools/script_audit.cpp)
target_link_libraries(aztec_script_audit PRIVATE aztec_engine_lib)
aztec_warnings(aztec_script_audit)
add_executable(aztec_campaign_probe tools/campaign_probe.cpp)
target_link_libraries(aztec_campaign_probe PRIVATE aztec_engine_lib)
aztec_warnings(aztec_campaign_probe)
if(Python3_Interpreter_FOUND)
  add_test(NAME campaign_probe COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tests/test_campaign_probe.py
    $<TARGET_FILE:aztec_campaign_probe> ${CMAKE_SOURCE_DIR}/docs/data)
  set_tests_properties(campaign_probe PROPERTIES LABELS "unit" TIMEOUT 30)
endif()
add_executable(test_scripts tests/test_scripts.cpp)
target_link_libraries(test_scripts PRIVATE aztec_engine_lib)
aztec_warnings(test_scripts)
add_test(NAME script_unit COMMAND test_scripts)
set_tests_properties(script_unit PROPERTIES LABELS "unit")

add_executable(test_hypno_ownership tests/test_hypno_ownership.cpp)
target_link_libraries(test_hypno_ownership PRIVATE aztec_engine_lib)
aztec_warnings(test_hypno_ownership)
add_test(NAME hypno_ownership COMMAND test_hypno_ownership)
set_tests_properties(hypno_ownership PROPERTIES LABELS "unit")
add_test(NAME script_campaign_inventory COMMAND aztec_script_audit --game ${CMAKE_SOURCE_DIR}/game --optional)
set_tests_properties(script_campaign_inventory PROPERTIES SKIP_RETURN_CODE 77 LABELS "game-data")
if(GAME_DIR)
  set_tests_properties(script_campaign_inventory PROPERTIES ENVIRONMENT "GAME_DIR=${GAME_DIR}")
endif()
if(Python3_Interpreter_FOUND)
  add_test(NAME script_audit COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tests/test_script_audit.py
    $<TARGET_FILE:aztec_script_audit>)
  set_tests_properties(script_audit PROPERTIES LABELS "unit" TIMEOUT 20)
endif()

# Oracle text parsing and long replay/save continuation use only synthetic worlds.
add_executable(test_oracle_packets tests/test_oracle_packets.c)
aztec_warnings(test_oracle_packets)
add_test(NAME oracle_packets COMMAND test_oracle_packets)
set_tests_properties(oracle_packets PROPERTIES LABELS "unit")
add_executable(test_determinism tests/test_determinism.cpp)
target_link_libraries(test_determinism PRIVATE aztec_engine_lib)
aztec_warnings(test_determinism)
target_compile_definitions(test_determinism PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
add_test(NAME determinism_state COMMAND test_determinism)
set_tests_properties(determinism_state PROPERTIES LABELS "unit")
if(Python3_Interpreter_FOUND)
  add_test(NAME determinism_processes COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_determinism_processes.py $<TARGET_FILE:test_determinism>)
  set_tests_properties(determinism_processes PROPERTIES LABELS "unit" TIMEOUT 150)
  add_test(NAME parity_controls COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/parity_report.py self-test)
  set_tests_properties(parity_controls PROPERTIES LABELS "unit" TIMEOUT 20)
  add_test(NAME parity_l2 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_parity_l2.py)
  set_tests_properties(parity_l2 PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  if(UNIX)
    add_test(NAME handoff_tools COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_handoff_tools.py)
    set_tests_properties(handoff_tools PROPERTIES LABELS "unit" TIMEOUT 30)
    add_test(NAME codex_supervisor COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_codex_supervisor.py)
    set_tests_properties(codex_supervisor PROPERTIES LABELS "unit" TIMEOUT 30)
  endif()
  add_test(NAME parity_triage_matrix COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_parity_triage.py)
  set_tests_properties(parity_triage_matrix PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME parity_scenarios COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_parity_run.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(parity_scenarios PROPERTIES LABELS "unit" TIMEOUT 30)
  add_test(NAME parity_visual_ui COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_parity_visual.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(parity_visual_ui PROPERTIES LABELS "unit" TIMEOUT 40)
  add_test(NAME render_compare COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_render_compare.py)
  set_tests_properties(render_compare PROPERTIES LABELS "unit;parity" TIMEOUT 40)
  add_test(NAME ui_capture COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ui_capture.py $<TARGET_FILE:aztec_engine>)
  # The expanded route decodes two sets of 15 full-size screenshots on CI runners.
  set_tests_properties(ui_capture PROPERTIES LABELS "unit;parity" TIMEOUT 90)
  add_test(NAME ui_diff COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ui_diff.py)
  set_tests_properties(ui_diff PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME gameplay_compare COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gameplay_compare.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(gameplay_compare PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME frontend_capture_controls COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ui_capture.py)
  set_tests_properties(frontend_capture_controls PROPERTIES LABELS "unit;parity" TIMEOUT 20)
endif()

# Synthetic UI captures stay in the build tree; no original screenshots are fixtures.
add_executable(test_mouse_grab tests/test_mouse_grab.cpp)
target_link_libraries(test_mouse_grab PRIVATE aztec_engine_lib)
aztec_warnings(test_mouse_grab)
add_test(NAME mouse_grab COMMAND test_mouse_grab)
set_tests_properties(mouse_grab PROPERTIES LABELS "unit" TIMEOUT 10
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")

add_executable(test_ui_screenshots tests/test_ui_screenshots.cpp)
target_link_libraries(test_ui_screenshots PRIVATE aztec_engine_lib)
target_compile_definitions(test_ui_screenshots PRIVATE AZTEC_TEST_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/docs/data")
aztec_warnings(test_ui_screenshots)
add_test(NAME ui_screenshots COMMAND test_ui_screenshots ${CMAKE_CURRENT_BINARY_DIR}/ui-screenshots)
set_tests_properties(ui_screenshots PROPERTIES LABELS "unit" TIMEOUT 30
  ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")

# L1 specifications and L8 event-window comparisons use synthetic inputs in CI.
if(Python3_Interpreter_FOUND)
  add_test(NAME descriptor_fields COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_descriptor_fields.py)
  set_tests_properties(descriptor_fields PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME tactic_measure COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tactic_measure.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(tactic_measure PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME town_compare COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_town_compare.py)
  set_tests_properties(town_compare PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME construction_compare COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_construction_compare.py)
  set_tests_properties(construction_compare PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME placement_compare COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_placement_compare.py)
  set_tests_properties(placement_compare PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME parity_ai COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_parity_ai.py)
  set_tests_properties(parity_ai PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME ai_measure COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ai_measure.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(ai_measure PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME projectile_measure COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_projectile_measure.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(projectile_measure PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME weapon_measure COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_weapon_measure.py)
  set_tests_properties(weapon_measure PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  add_test(NAME transport_measure COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_transport_measure.py)
  set_tests_properties(transport_measure PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  add_test(NAME parity_rules COMMAND ${Python3_EXECUTABLE} -I
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_parity_rules.py)
  set_tests_properties(parity_rules PROPERTIES LABELS "unit;parity" TIMEOUT 20)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME parity_rules_private COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tools/parity_rules.py probe
      --game ${CMAKE_CURRENT_SOURCE_DIR}/game --runtime ${CMAKE_CURRENT_BINARY_DIR}/aztec_recomp
      --id l1_speed_cannon --output ${CMAKE_CURRENT_SOURCE_DIR}/work/parity/ctest-l1)
    set_tests_properties(parity_rules_private PROPERTIES LABELS "game-data;parity"
      SKIP_RETURN_CODE 77 TIMEOUT 60)
  endif()
endif()

# Compile the hand-written reference observer without generated code or private data.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(test_l0_observer tests/test_l0_observer.c runtime/l0_observer.c)
  target_include_directories(test_l0_observer PRIVATE runtime)
  target_link_libraries(test_l0_observer PRIVATE Threads::Threads)
  aztec_warnings(test_l0_observer)
  if(Python3_Interpreter_FOUND)
    add_test(NAME shared_l0 COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_shared_l0.py $<TARGET_FILE:aztec_engine> $<TARGET_FILE:test_l0_observer>)
    set_tests_properties(shared_l0 PROPERTIES LABELS "unit;parity" TIMEOUT 30)
    add_test(NAME production_measure COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_production_measure.py)
    set_tests_properties(production_measure PROPERTIES LABELS "unit;parity" TIMEOUT 30)
  endif()
endif()

add_executable(test_transport tests/test_transport.cpp)
target_link_libraries(test_transport PRIVATE aztec_engine_lib)
aztec_warnings(test_transport)
add_test(NAME transport COMMAND test_transport)
set_tests_properties(transport PROPERTIES LABELS "unit")
if(Python3_Interpreter_FOUND)
  add_test(NAME transport_playtest COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/test_transport_playtest.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(transport_playtest PROPERTIES LABELS "unit" TIMEOUT 60)
endif()

if(Python3_Interpreter_FOUND)
  add_test(NAME playthrough_framework COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/test_playthrough_framework.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(playthrough_framework PROPERTIES LABELS "unit" TIMEOUT 60)
  add_test(NAME pathing_stress COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/test_pathing_stress.py $<TARGET_FILE:aztec_engine>)
  set_tests_properties(pathing_stress PROPERTIES LABELS "unit" TIMEOUT 120)
endif()
