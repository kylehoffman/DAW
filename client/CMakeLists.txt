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

# ---- P1 walking-skeleton GUI client ------------------------------------------
juce_add_gui_app(daw_client PRODUCT_NAME "DAW P1")
target_sources(daw_client PRIVATE app/Main.cpp)
target_compile_definitions(daw_client PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(daw_client PRIVATE
  yrs_ffi
  juce::juce_gui_extra
  juce::juce_audio_devices
  juce::juce_audio_formats
  juce::juce_audio_basics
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
