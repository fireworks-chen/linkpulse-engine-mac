# macos specific compile definitions

add_compile_definitions(SUNSHINE_PLATFORM="macos")

execute_process(
        COMMAND git -C "${CMAKE_SOURCE_DIR}" rev-parse --short HEAD
        OUTPUT_VARIABLE LINKPULSE_ENGINE_GIT_REV
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
if(NOT LINKPULSE_ENGINE_GIT_REV)
    set(LINKPULSE_ENGINE_GIT_REV "unknown")
endif()
add_compile_definitions(LINKPULSE_ENGINE_GIT_REV="${LINKPULSE_ENGINE_GIT_REV}")

set(SUNSHINE_ASSETS_DIR "assets")
set(SUNSHINE_ASSETS_DIR_DEF "assets")

if(NOT BOOST_USE_STATIC AND NOT CPM_BOOST_USED)
    ADD_DEFINITIONS(-DBOOST_LOG_DYN_LINK)
endif()

list(APPEND SUNSHINE_EXTERNAL_LIBRARIES
        ${APP_KIT_LIBRARY}
        ${APP_SERVICES_LIBRARY}
        ${AUDIO_TOOLBOX_LIBRARY}
        ${AUDIO_UNIT_LIBRARY}
        ${CORE_AUDIO_LIBRARY}
        ${CORE_MEDIA_LIBRARY}
        ${CORE_VIDEO_LIBRARY}
        ${FOUNDATION_LIBRARY}
        ${IOKIT_LIBRARY}
        ${SCREEN_CAPTURE_KIT_LIBRARY}
        ${VIDEO_TOOLBOX_LIBRARY})

set(PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/macos/av_audio.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/av_audio.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/av_img_t.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/display.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/display_helpers.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/display_helpers.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/engine_telemetry.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/input.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/microphone.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/misc.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/misc.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/parent_watchdog.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/parent_watchdog.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/power_activity.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/power_activity.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/publish.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/sc_capture.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/sc_capture.mm"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/sc_capture_loop.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/sc_capture_loop.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/vt_encoder.h"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/vt_encoder.mm"
        "${tpcircularbuffer_SOURCE_DIR}/TPCircularBuffer.c"
        "${tpcircularbuffer_SOURCE_DIR}/TPCircularBuffer.h")
