find_package(LibDataChannel CONFIG REQUIRED)
find_package(Opus CONFIG REQUIRED)
find_package(ffmpeg REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(eidolon_host
    src/main.cpp
    src/capture/dxgi_capturer.cpp
    src/color_converter/d3d11_video_processor.cpp
    src/encoder/nvenc_encoder.cpp
    src/audio/wasapi_opus_capturer.cpp
    src/input/windows_input_injector.cpp
    src/network/webrtc_streamer.cpp
)

target_include_directories(eidolon_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nvenc/include
    ${FFMPEG_INCLUDE_DIRS}
)

target_link_libraries(eidolon_host PRIVATE
    eidolon_common
    LibDataChannel::LibDataChannel
    Opus::opus
    nlohmann_json::nlohmann_json
    ${FFMPEG_LIBRARIES}
    d3d11.lib
    dxgi.lib
    dxguid.lib
    mfplat.lib
    mfuuid.lib
    mmdevapi.lib
    avrt.lib
    user32.lib
)

add_executable(desktop_frame_test EXCLUDE_FROM_ALL tests/desktop_frame.cpp)
target_include_directories(desktop_frame_test PRIVATE include)

add_executable(video_rates_test EXCLUDE_FROM_ALL tests/video_rates.cpp)
target_include_directories(video_rates_test PRIVATE include ../common/include)

add_executable(nvenc_rates_test EXCLUDE_FROM_ALL tests/nvenc_rates.cpp src/encoder/nvenc_encoder.cpp)
target_include_directories(nvenc_rates_test PRIVATE include ../third_party/nvenc/include)

add_executable(frame_pacer_test EXCLUDE_FROM_ALL tests/frame_pacer.cpp)
target_include_directories(frame_pacer_test PRIVATE include)

add_executable(input_watchdog_test EXCLUDE_FROM_ALL tests/input_watchdog.cpp src/input/windows_input_injector.cpp)
target_include_directories(input_watchdog_test PRIVATE include)
target_link_libraries(input_watchdog_test PRIVATE user32.lib)

add_executable(audio_capture_test EXCLUDE_FROM_ALL tests/audio_capture.cpp)
target_include_directories(audio_capture_test PRIVATE include)
