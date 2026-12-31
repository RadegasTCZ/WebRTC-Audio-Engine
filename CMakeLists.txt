# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 RadegasTCZ
cmake_minimum_required(VERSION 3.25)
project(WebrtcVoiceApo LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build x64 only (audiodg.exe is 64-bit).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static CRT: audiodg must not depend on a VC++ redistributable being installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# WebRTC's checks keep __FILE__ in the binary: trim the build folder's path from it.
cmake_path(GET CMAKE_SOURCE_DIR PARENT_PATH workspace_dir)
cmake_path(NATIVE_PATH workspace_dir workspace_native)
cmake_path(NATIVE_PATH CMAKE_SOURCE_DIR source_native)
add_compile_options("/d1trimfile:${source_native}\\..\\" "/d1trimfile:${workspace_native}\\")

# --- Upstream WebRTC (AEC3, NS, AGC2, limiter), built from pinned sources (scripts/Fetch-Upstream.ps1)
include(cmake/WebrtcUpstream.cmake)

# --- Settings + log (shared by the audio effect and the settings app; no WebRTC)
add_library(settings_core STATIC src/Settings.cpp src/Settings.h src/Log.cpp src/Log.h src/Telemetry.cpp src/Telemetry.h)
target_compile_definitions(settings_core PUBLIC UNICODE _UNICODE NOMINMAX)
target_compile_options(settings_core PRIVATE /W4 /guard:cf)
target_link_libraries(settings_core PUBLIC advapi32 ole32)

# --- RNNoise (second stage of Voice Isolation): plain C, SSE2 only, no CPU dispatch, weights from a resource
add_library(rnnoise STATIC
  third_party/rnnoise/detector.c
  third_party/rnnoise/detector.h
  third_party/rnnoise/src/rnn.c
  third_party/rnnoise/src/pitch.c
  third_party/rnnoise/src/celt_lpc.c
  third_party/rnnoise/src/rnnoise_tables.c
  third_party/rnnoise/src/parse_lpcnet_weights.c
  third_party/rnnoise/src/rnn_kiss_fft.c
  third_party/rnnoise/src/nnet_sse2.c
  third_party/rnnoise/src/nnet_default_sse2.c
  third_party/rnnoise/src/rnnoise_model_init.c
)
target_include_directories(rnnoise PUBLIC third_party/rnnoise PRIVATE third_party/rnnoise/include third_party/rnnoise/src)
target_compile_definitions(rnnoise PRIVATE USE_WEIGHTS_FILE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
target_compile_options(rnnoise PRIVATE /W0 /guard:cf)
# The model is a resource of the program that uses it: add this file to the target's sources.
set(RNNOISE_MODEL_RC ${CMAKE_CURRENT_SOURCE_DIR}/src/RnnoiseModel.rc)
set(RNNOISE_MODEL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/rnnoise/models)
set_source_files_properties(${RNNOISE_MODEL_RC} PROPERTIES OBJECT_DEPENDS ${RNNOISE_MODEL_DIR}/rnnoise_light.bin)

# --- Our processing core
add_library(voice_core STATIC
  third_party/speexdsp/resample.c
  src/VoiceProcessor.cpp
  src/VoiceProcessor.h
  src/AgcStage.cpp
  src/AgcStage.h
  src/AecConfig.h
  src/ReferenceRing.h
  src/EchoTimeline.h
  src/EchoTiming.cpp
  src/EchoTiming.h
  src/ReferenceSync.cpp
  src/ReferenceSync.h
  src/SmoothNs.cpp
  src/SmoothNs.h
  src/VoiceEnhancer.cpp
  src/VoiceEnhancer.h
)
target_include_directories(voice_core PUBLIC third_party/speexdsp)
set_source_files_properties(third_party/speexdsp/resample.c PROPERTIES COMPILE_OPTIONS "/W0")
target_compile_definitions(voice_core PUBLIC NOMINMAX _USE_MATH_DEFINES)
target_compile_options(voice_core PRIVATE /W3 /guard:cf)
target_link_libraries(voice_core PUBLIC webrtc_apm settings_core PRIVATE rnnoise)

# --- Settings app (a normal desktop app: it DOES get a manifest, unlike the APO DLL)
# App icon: drawn at build time by MakeIcon from app/Glyph.h (the same drawing as the tray icon).
add_executable(MakeIcon tools/MakeIcon.cpp app/Glyph.h)
set(APP_ICON_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

# Version resource numbers (src/VersionInfo.rc.inc). A development version.h (major.minor from the component
# INF's DriverVer, then 0.0) is written only when there is none: scripts/Build-Package.ps1 writes the release
# one (the driver packages' version) and rebuilds the binaries, and a later configure must not undo that.
if(NOT EXISTS ${APP_ICON_DIR}/version.h)
  file(STRINGS package/component/WebrtcAudioEngine.inf WAE_DRIVERVER REGEX "^DriverVer")
  string(REGEX MATCH "([0-9]+)[.]([0-9]+)[.][0-9]+[.][0-9]+" _ "${WAE_DRIVERVER}")
  set(WAE_DEV_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.0.0")
  set(WAE_DEV_BIN "${CMAKE_MATCH_1},${CMAKE_MATCH_2},0,0")
  configure_file(cmake/version.h.in ${APP_ICON_DIR}/version.h @ONLY)
endif()
add_custom_command(OUTPUT ${APP_ICON_DIR}/WebrtcAudioEngine.ico
    COMMAND ${CMAKE_COMMAND} -E make_directory ${APP_ICON_DIR}
    COMMAND MakeIcon ${APP_ICON_DIR}/WebrtcAudioEngine.ico
    DEPENDS MakeIcon app/Glyph.h
    COMMENT "Generating the app icon")
add_executable(WebrtcAudioEngineSettings WIN32 app/SettingsApp.cpp app/TrayFlyout.cpp app/TrayLog.cpp app/TrayLog.h app/SessionWatch.cpp app/SessionWatch.h app/TrayStatus.cpp app/TrayStatus.h app/Theme.cpp app/Theme.h app/MicStatus.cpp app/MicStatus.h app/Setup.cpp app/Ui.cpp app/Ui.h app/App.h app/Glyph.h
    app/SettingsApp.manifest app/SettingsApp.rc ${APP_ICON_DIR}/WebrtcAudioEngine.ico)
target_include_directories(WebrtcAudioEngineSettings PRIVATE ${APP_ICON_DIR})
set_source_files_properties(app/SettingsApp.rc PROPERTIES OBJECT_DEPENDS ${APP_ICON_DIR}/WebrtcAudioEngine.ico)
target_link_libraries(WebrtcAudioEngineSettings PRIVATE settings_core comctl32 shell32 user32 gdi32 dwmapi msimg32 wtsapi32 userenv
    runtimeobject)   # runtimeobject: the accent colours through UISettings (WinRT ABI, no C++/WinRT)
target_compile_options(WebrtcAudioEngineSettings PRIVATE /W4 /permissive- /guard:cf)
target_link_options(WebrtcAudioEngineSettings PRIVATE /guard:cf)

add_library(WebrtcVoiceApo SHARED
  src/DllMain.cpp
  src/EngineApo.cpp
  src/EngineApo.h
  src/Guids.h
  src/WebrtcVoiceApo.def
  src/WebrtcVoiceApo.rc
  ${RNNOISE_MODEL_RC}
)
target_include_directories(WebrtcVoiceApo PRIVATE ${APP_ICON_DIR} ${RNNOISE_MODEL_DIR})   # version.h for the version resource
target_link_libraries(WebrtcVoiceApo PRIVATE voice_core)

target_compile_definitions(WebrtcVoiceApo PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(WebrtcVoiceApo PRIVATE /W4 /permissive- /EHsc /guard:cf)

# No embedded manifest: an APO DLL with a manifest fails to load in protected audiodg.
target_link_options(WebrtcVoiceApo PRIVATE /MANIFEST:NO /guard:cf /DYNAMICBASE /NXCOMPAT /MAP)  # .map in the build folder: which object each function came from (diagnostics)

target_link_libraries(WebrtcVoiceApo PRIVATE
  audiobaseprocessingobject  # CBaseAudioProcessingObject (Windows SDK)
  audiomediatypecrt          # CreateAudioMediaType helpers used by the base class
  ole32 oleaut32 uuid advapi32 propsys
)

# --- MSI custom actions (installer/Product.wxs, built into an MSI by scripts/Build-Msi.ps1)
add_library(SetupActions SHARED installer/SetupActions.cpp installer/SetupActions.rc)
target_include_directories(SetupActions PRIVATE ${APP_ICON_DIR})
target_compile_definitions(SetupActions PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(SetupActions PRIVATE /W4 /permissive- /EHsc /guard:cf)
target_link_options(SetupActions PRIVATE /guard:cf)
target_link_libraries(SetupActions PRIVATE msi setupapi newdev crypt32 advapi32 shell32 ole32)

# Offline smoke test that drives the APO like audiodg does (no install needed).
add_executable(ApoHarness tests/ApoHarness.cpp)
target_compile_definitions(ApoHarness PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(ApoHarness PRIVATE audiomediatypecrt ole32 uuid)
add_dependencies(ApoHarness WebrtcVoiceApo)

# Offline tests of the processing core.
add_executable(ProcessorTests tests/ProcessorTests.cpp ${RNNOISE_MODEL_RC})
target_include_directories(ProcessorTests PRIVATE ${RNNOISE_MODEL_DIR})
target_link_libraries(ProcessorTests PRIVATE voice_core)
target_link_options(ProcessorTests PRIVATE /STACK:8388608)   # main() holds many whole processors

# Offline tests of the settings app's pure logic (accent contrast guard, microphone status). No window, no audio.
add_executable(AppTests tests/AppTests.cpp app/Theme.cpp app/Theme.h app/MicStatus.cpp app/MicStatus.h)
target_compile_definitions(AppTests PRIVATE UNICODE _UNICODE NOMINMAX)
target_compile_options(AppTests PRIVATE /W4 /permissive-)

# Opens the mic through WASAPI in a chosen category / RAW mode and reports errors + level.
add_executable(CaptureTest tests/CaptureTest.cpp)
target_compile_definitions(CaptureTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(CaptureTest PRIVATE ole32 uuid settings_core)

# Plays octave tones and compares the played level with the WASAPI loopback and our echo reference
# (does speaker processing such as Dolby sit before the reference tap?).
add_executable(PathProbe tests/PathProbe.cpp)
target_compile_definitions(PathProbe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(PathProbe PRIVATE ole32 uuid settings_core)

# Real sample clock of every audio device vs the PC timer and vs each other (drift the echo canceller
# must follow), plus lost-audio detection. Speakers play digital silence.
add_executable(ClockProbe tests/ClockProbe.cpp)
target_compile_definitions(ClockProbe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(ClockProbe PRIVATE ole32)

# Echo timing in an aecdump WAV (DiagDumpSeconds): does the echo arrive after the reference?
add_executable(AecDumpXcorr tests/AecDumpXcorr.cpp)
target_link_libraries(AecDumpXcorr PRIVATE voice_core)
