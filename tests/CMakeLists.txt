cmake_minimum_required(VERSION 3.12)
project(LiThermalTests LANGUAGES C CXX)
enable_testing()

add_library(runtime STATIC ../src/runtimeStats.cpp ../src/systemTuning.cpp
    ../src/usbFeed.cpp ../src/tinyJpeg.cpp)
target_include_directories(runtime PRIVATE ../include)
target_compile_features(runtime PRIVATE cxx_std_14)

function(add_thermal_test name timeout)
    add_executable(${name}_tests ${ARGN})
    target_include_directories(${name}_tests PRIVATE ../include)
    target_compile_features(${name}_tests PRIVATE cxx_std_14)
    target_compile_options(${name}_tests PRIVATE -Werror=return-type -UNDEBUG)
    target_link_libraries(${name}_tests PRIVATE pthread m)
    if(NOT name MATCHES "^display_" AND NOT name STREQUAL "system_tuning")
        target_link_libraries(${name}_tests PRIVATE runtime)
    endif()
    if(COMMAND lithermal_cedar AND "../src/videoCodec.cpp" IN_LIST ARGN)
        lithermal_cedar(${name}_tests)
    endif()
    add_test(NAME ${name} COMMAND ${name}_tests)
    set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout})
endfunction()

set(codec_sources ../src/videoCodec.cpp ../src/previewQuality.cpp)
set(video_sources ${codec_sources} ../src/videoPlayer.cpp
    ../src/videoRecorder.cpp ../src/recordingFile.cpp ../src/utils/recordingTimeline.cpp)
set(temperature_sources ../src/temperature.cpp ../src/cJSON.c)
set(temperature_file_sources ../src/thermalMap.cpp ../src/utils/thermalFiles.cpp
    ../src/utils/filenameAllocator.cpp ../src/utils/mediaFile.cpp)
set(ffmpeg_libs avformat avcodec avutil swscale)
add_thermal_test(p0 60 p0.cpp ${video_sources} ${temperature_sources}
    ../src/cameraWorker.cpp ../src/utils/mediaFile.cpp)
target_link_libraries(p0_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(recording 40 recording.cpp ../src/utils/mediaFile.cpp ${video_sources} ${temperature_sources})
target_link_libraries(recording_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(recording_loop 60 recording_loop.cpp
    ${codec_sources} ../src/videoRecorder.cpp ../src/recordingFile.cpp
    ../src/utils/recordingTimeline.cpp ../src/utils/mediaFile.cpp ${temperature_sources})
target_link_libraries(recording_loop_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(preview_tone 40 preview_tone.cpp ../src/utils/mediaFile.cpp ${video_sources} ${temperature_sources})
target_link_libraries(preview_tone_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(chroma 25 chroma.cpp ${codec_sources})
target_compile_definitions(chroma_tests PRIVATE TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_link_libraries(chroma_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(preview_quality 60 preview_quality.cpp ${codec_sources})
target_link_libraries(preview_quality_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(decode 45 decode.cpp ${codec_sources})
target_link_libraries(decode_tests PRIVATE ${ffmpeg_libs})
target_compile_definitions(decode_tests PRIVATE LITHERMAL_CEDAR_TEST=1 TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_thermal_test(usb_camera 45 usb_camera.cpp ../src/usbCamera.cpp ../src/usbTemperature.cpp
    ../src/usbFrames.cpp ../src/uvcOutput.cpp)
target_compile_definitions(usb_camera_tests PRIVATE LITHERMAL_USB_VERSION="version"
    TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_link_libraries(usb_camera_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(usb_pump 15 usb_pump.c)
add_thermal_test(usb_gadget 25 usb_gadget.cpp)
add_thermal_test(uvc_output 25 uvc_output.cpp ../src/uvcOutput.cpp)
add_thermal_test(usb_frames 45 usb_frames.cpp ../src/usbFrames.cpp)
target_compile_definitions(usb_frames_tests PRIVATE TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_link_libraries(usb_frames_tests PRIVATE ${ffmpeg_libs})
add_thermal_test(boot_policy 10 boot_policy.cpp ../src/bootPolicy.cpp)
add_thermal_test(system_tuning 20 system_tuning.cpp ../src/systemTuning.cpp ../src/runtimeStats.cpp)
target_compile_definitions(system_tuning_tests PRIVATE LITHERMAL_PROC_ROOT="proc")
add_thermal_test(thermal_sr 120 thermal_sr.cpp ../src/thermalSR.cpp ../src/thermalMap.cpp)
add_thermal_test(camera_http 65 cameraHttp.cpp ../src/cameraUtils.cpp ${temperature_file_sources}
    ../src/cameraWorker.cpp ${temperature_sources} ../src/captureSR.cpp ../src/thermalSR.cpp
    ../src/utils/srPhoto.cpp ../src/utils/recordingTimeline.cpp)
target_link_libraries(camera_http_tests PRIVATE ${ffmpeg_libs})
target_compile_definitions(camera_http_tests PRIVATE TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_thermal_test(camera 25 cameraWorker.cpp ../src/cameraWorker.cpp ${temperature_sources})
add_thermal_test(gallery 90 gallery.cpp ../src/utils/filenameAllocator.cpp ../src/utils/mediaFile.cpp)
add_thermal_test(storage 30 storage.cpp ../src/utils/filenameAllocator.cpp ../src/utils/mediaFile.cpp)
add_thermal_test(battery 25 ui_battery.cpp)
add_thermal_test(diagnostic_log 30 diagnostic_log.cpp ../src/diagnosticLog.cpp ../src/utils/mediaFile.cpp)
target_compile_definitions(diagnostic_log_tests PRIVATE LITHERMAL_DIAGNOSTIC_DIRECTORY="UDISK")
# Limit read-back fault injection to these tests. Keep libc close() in the
# call path so sanitizers see descriptor lifetimes on concurrent writers.
set_property(TARGET storage_tests diagnostic_log_tests APPEND_STRING PROPERTY LINK_FLAGS " -Wl,--wrap=close")
add_thermal_test(power_policy 10 power_policy.cpp ../src/powerPolicy.cpp)
add_thermal_test(settings 20 settings.cpp ../src/settingsStorage.cpp)
target_compile_definitions(settings_tests PRIVATE SETTINGS_PATH="settings.dat")
add_thermal_test(display_driver 10 display_driver.c)
target_include_directories(display_driver_tests PRIVATE ../libs)
add_thermal_test(display_direct 10 display_driver.c)
target_include_directories(display_direct_tests PRIVATE ../libs)
target_compile_definitions(display_direct_tests PRIVATE TEST_DIRECT_FB=1)
add_thermal_test(camera_config 15 cameraConfig.cpp ../src/cameraConfig.cpp)

add_thermal_test(thermal_files 75 thermal_files.cpp ${temperature_file_sources})
add_thermal_test(thermal_monitor 15 thermal_monitor.cpp ../src/thermalMonitor.cpp)
add_thermal_test(thermal_map 15 thermal_map.cpp ../src/thermalMap.cpp)

option(LITHERMAL_UI_TESTS "Run LVGL on a memory display with rlottie" OFF)
if(LITHERMAL_UI_TESTS)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(LV_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../include/lv_conf.h")
    add_subdirectory(../libs/lvgl lvgl EXCLUDE_FROM_ALL)
    target_include_directories(lvgl PRIVATE ../rlottie_inc)

    function(add_ui_test name)
        add_thermal_test(${name} 120 ${ARGN} ../src/animations.cpp)
        target_include_directories(${name}_tests PRIVATE ../libs ../rlottie_inc)
        target_link_libraries(${name}_tests PRIVATE lvgl rlottie ${ffmpeg_libs})
    endfunction()

    set(gallery_sources ${codec_sources} ../src/utils/recordingTimeline.cpp ../src/utils/srPhoto.cpp ${temperature_file_sources}
        ../src/ui/thermalPanel.cpp ../src/ui/menu/thermalReview.cpp
        ../src/imgs/clapperboard.c ../src/fonts/ui_font_ali24.c)
    add_ui_test(thermal_panel thermal_panel.cpp ../src/ui/thermalPanel.cpp
        ../src/thermalMap.cpp ../src/customtick.c)
    add_ui_test(gallery_ui gallery_ui.cpp ${gallery_sources} ../src/customtick.c)
    set(tools_sources ../src/ui/menu/deviceTools.cpp ../src/fonts/ui_font_tools16.c)
    add_ui_test(power_display power_display.cpp ../src/powerPolicy.cpp
        ../src/ui/batteryCard.cpp ../src/imgs/bolt.c)
    target_include_directories(power_display_tests PRIVATE ../linux_include)
    add_ui_test(device_tools device_tools.cpp ${tools_sources} ../src/customtick.c)
    add_ui_test(menu_focus menu_focus.cpp ../src/powerPolicy.cpp ${tools_sources}
        ../src/ui/button_2.cpp ../src/ui/menu/basic.cpp ../src/ui/menu/system.cpp
        ${gallery_sources} ../src/fonts/ui_font_chinese16.c ../src/fonts/ui_font_fontawesome24.c)
    add_ui_test(overlays ui_overlays.cpp ../src/boot_wait.cpp ../src/cameraConfig.cpp
        ../src/ui/crosshairs.cpp ../src/ui/batteryCard.cpp ../src/imgs/bootlogo_full.c
        ../src/imgs/bolt.c ../src/fonts/crosshairs.c)
    add_ui_test(preview preview_ui.cpp ../src/diagnosticLog.cpp ${tools_sources} ${video_sources} ${temperature_sources}
        ../src/cameraWorker.cpp ../src/cameraConfig.cpp ../src/utils/mediaFile.cpp
        ../src/thermalMonitor.cpp ../src/ui/camera.cpp ../src/ui/graph.cpp ../src/ui/crosshairs.cpp
        ../src/fonts/crosshairs.c ../src/customtick.c)
    target_compile_definitions(preview_tests PRIVATE LV_CONF_INCLUDE_SIMPLE LITHERMAL_DIAGNOSTIC_DIRECTORY=".")
endif()

# These checks use an emulated ADB listing and private synthetic files only.
if(NOT CMAKE_CROSSCOMPILING)
    # Native exec of the same test binary. QEMU user mode has no registered
    # ARM binfmt on a typical WSL installation.
    add_thermal_test(usb_guard 20 usb_guard.cpp ../src/usbGuard.cpp)
    target_compile_definitions(usb_guard_tests PRIVATE LITHERMAL_USB_LOCK="lock")
    find_package(Python3 3.7 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        foreach(tool board_check check_export check_timeline tina_image usb_temperature)
            add_test(NAME ${tool} COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/${tool}_test.py")
            set_tests_properties(${tool} PROPERTIES TIMEOUT 15)
        endforeach()
    endif()
endif()
