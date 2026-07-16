cmake_minimum_required(VERSION 3.22)
project(DAWClient VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Reuse the JUCE checkout fetched for the P0 spike when present (no network).
set(SPIKE_JUCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../spikes/engine/build/_deps/juce-src")
if(EXISTS "${SPIKE_JUCE_DIR}/CMakeLists.txt")
  set(FETCHCONTENT_SOURCE_DIR_JUCE "${SPIKE_JUCE_DIR}" CACHE PATH "" FORCE)
endif()

include(FetchContent)
FetchContent_Declare(
  JUCE
  GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
  GIT_TAG 8.0.8
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(JUCE)

# ---- yrs C FFI (vendored y-crdt, built via cargo at v0.26.0) ----------------
set(YRS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/y-crdt")
set(YRS_LIB "${YRS_DIR}/target/release/libyrs.a")
if(NOT EXISTS "${YRS_LIB}")
  message(FATAL_ERROR "libyrs.a not found — run: cd vendor/y-crdt && cargo build --release -p yffi")
endif()
add_library(yrs_ffi STATIC IMPORTED)
set_target_properties(yrs_ffi PROPERTIES
  IMPORTED_LOCATION "${YRS_LIB}"
  INTERFACE_INCLUDE_DIRECTORIES "${YRS_DIR}/tests-ffi/include"
)

# ---- engine core tests (headless) -------------------------------------------
juce_add_console_app(engine_tests PRODUCT_NAME "engine_tests")
target_sources(engine_tests PRIVATE tests/engine_tests.cpp)
target_compile_definitions(engine_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(engine_tests PRIVATE
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- GUI client (P1 skeleton + P2 locks/undo + P3 recording) -----------------
juce_add_gui_app(daw_client
  PRODUCT_NAME "DAW P1"
  MICROPHONE_PERMISSION_ENABLED TRUE
  MICROPHONE_PERMISSION_TEXT "Recording audio from your interface")
target_sources(daw_client PRIVATE app/Main.cpp)
target_compile_definitions(daw_client PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(daw_client PRIVATE
  yrs_ffi
  juce::juce_gui_extra
  juce::juce_audio_devices
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_cryptography
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- live sync end-to-end (real server + JS peer; see tests/run_e2e.sh) -----
juce_add_console_app(sync_e2e PRODUCT_NAME "sync_e2e")
target_sources(sync_e2e PRIVATE tests/sync_e2e.cpp)
target_compile_definitions(sync_e2e PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(sync_e2e PRIVATE
  yrs_ffi
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- TestGain fixture plugin (P4 test fixture; never ships) -------------------
juce_add_plugin(TestGain
  PRODUCT_NAME "TestGain"
  COMPANY_NAME "DAW Tests"
  PLUGIN_MANUFACTURER_CODE Dwts
  PLUGIN_CODE Tgn1
  FORMATS VST3
  COPY_PLUGIN_AFTER_BUILD FALSE)
target_sources(TestGain PRIVATE testplugin/TestGain.cpp)
target_compile_definitions(TestGain PUBLIC
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(TestGain PRIVATE
  juce::juce_audio_processors
  juce::juce_audio_utils
  juce::juce_recommended_config_flags
)

# ---- out-of-process plugin scanner (P4, §5.1) ---------------------------------
juce_add_console_app(plugin_scanner PRODUCT_NAME "plugin_scanner")
target_sources(plugin_scanner PRIVATE tools/plugin_scanner.cpp)
target_compile_definitions(plugin_scanner PRIVATE
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_AU=1)
target_link_libraries(plugin_scanner PRIVATE
  juce::juce_audio_processors
  juce::juce_audio_utils
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- sandboxed plugin host (P4, §5.1: one plugin per process) -----------------
juce_add_console_app(plugin_host PRODUCT_NAME "plugin_host")
target_sources(plugin_host PRIVATE tools/plugin_host.cpp)
target_compile_definitions(plugin_host PRIVATE
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_AU=1
  JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(plugin_host PRIVATE
  juce::juce_audio_processors
  juce::juce_audio_utils
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- sandbox bridge tests (real child process + TestGain) ---------------------
juce_add_console_app(sandbox_tests PRODUCT_NAME "sandbox_tests")
target_sources(sandbox_tests PRIVATE tests/sandbox_tests.cpp)
target_compile_definitions(sandbox_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(sandbox_tests PRIVATE
  juce::juce_events
  juce::juce_core
  juce::juce_recommended_config_flags
)

# ---- plugin chain tests (CRDT slots -> compiler -> engine -> sandbox, PDC) ----
juce_add_console_app(plugin_chain_tests PRODUCT_NAME "plugin_chain_tests")
target_sources(plugin_chain_tests PRIVATE tests/plugin_chain_tests.cpp)
target_compile_definitions(plugin_chain_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(plugin_chain_tests PRIVATE
  yrs_ffi
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- blob pipeline tests (sandbox state -> asset store -> CRDT -> restore) ----
juce_add_console_app(blob_pipeline_tests PRODUCT_NAME "blob_pipeline_tests")
target_sources(blob_pipeline_tests PRIVATE tests/blob_pipeline_tests.cpp)
target_compile_definitions(blob_pipeline_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(blob_pipeline_tests PRIVATE
  yrs_ffi
  juce::juce_audio_formats
  juce::juce_cryptography
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- recording tests (headless, synthetic input) -----------------------------
juce_add_console_app(recording_tests PRODUCT_NAME "recording_tests")
target_sources(recording_tests PRIVATE tests/recording_tests.cpp)
target_compile_definitions(recording_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(recording_tests PRIVATE
  juce::juce_audio_formats
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- real-device probe (Scarlett; run manually from a terminal) ---------------
juce_add_console_app(scarlett_probe PRODUCT_NAME "scarlett_probe")
target_sources(scarlett_probe PRIVATE tests/scarlett_probe.cpp)
target_compile_definitions(scarlett_probe PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(scarlett_probe PRIVATE
  juce::juce_audio_devices
  juce::juce_audio_formats
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- transfer manager tests (real asset store; see tests/run_transfer_tests.sh)
juce_add_console_app(transfer_tests PRODUCT_NAME "transfer_tests")
target_sources(transfer_tests PRIVATE tests/transfer_tests.cpp)
target_compile_definitions(transfer_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(transfer_tests PRIVATE
  juce::juce_audio_formats
  juce::juce_cryptography
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- CRDT state-layer tests (yrs FFI + JS interop) ---------------------------
juce_add_console_app(crdt_tests PRODUCT_NAME "crdt_tests")
target_sources(crdt_tests PRIVATE tests/crdt_tests.cpp)
target_compile_definitions(crdt_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(crdt_tests PRIVATE
  yrs_ffi
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- 50-instance callback budget bench (P4 exit criterion) --------------------
juce_add_console_app(budget_bench PRODUCT_NAME "budget_bench")
target_sources(budget_bench PRIVATE tests/budget_bench.cpp)
target_compile_definitions(budget_bench PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(budget_bench PRIVATE
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- loopback alignment probe (P3 exit criterion; needs physical patch) -------
juce_add_console_app(loopback_probe PRODUCT_NAME "loopback_probe")
target_sources(loopback_probe PRIVATE tests/loopback_probe.cpp)
target_compile_definitions(loopback_probe PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(loopback_probe PRIVATE
  juce::juce_audio_devices
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- offline render engine tests (P5a) -----------------------------------------
juce_add_console_app(offline_render_tests PRODUCT_NAME "offline_render_tests")
target_sources(offline_render_tests PRIVATE tests/offline_render_tests.cpp)
target_compile_definitions(offline_render_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(offline_render_tests PRIVATE
  juce::juce_audio_formats
  juce::juce_audio_basics
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- P5 render-path tests (freeze/stems/export; see tests/run_render_tests.sh)
juce_add_console_app(render_tests PRODUCT_NAME "render_tests")
target_sources(render_tests PRIVATE tests/render_tests.cpp)
target_compile_definitions(render_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(render_tests PRIVATE
  yrs_ffi
  juce::juce_audio_formats
  juce::juce_cryptography
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- U1 timebase tests ----------------------------------------------------------
juce_add_console_app(timebase_tests PRODUCT_NAME "timebase_tests")
target_sources(timebase_tests PRIVATE tests/timebase_tests.cpp)
target_compile_definitions(timebase_tests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(timebase_tests PRIVATE
  juce::juce_core
  juce::juce_events
  juce::juce_recommended_config_flags
)

# ---- TestSynth fixture instrument (U5 test fixture; never ships) --------------
juce_add_plugin(TestSynth
  PRODUCT_NAME "TestSynth"
  COMPANY_NAME "DAW Tests"
  PLUGIN_MANUFACTURER_CODE Dwts
  PLUGIN_CODE Tsy1
  IS_SYNTH TRUE
  NEEDS_MIDI_INPUT TRUE
  FORMATS VST3
  COPY_PLUGIN_AFTER_BUILD FALSE)
target_sources(TestSynth PRIVATE testplugin/TestSynth.cpp)
target_compile_definitions(TestSynth PUBLIC
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(TestSynth PRIVATE
  juce::juce_audio_processors
  juce::juce_audio_utils
  juce::juce_recommended_config_flags
)
