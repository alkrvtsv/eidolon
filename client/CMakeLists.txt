find_package(LibDataChannel CONFIG REQUIRED)
find_package(Opus CONFIG REQUIRED)
find_package(SDL2 CONFIG REQUIRED)
find_package(FFMPEG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(eidolon_client
    tests/frame_history.cpp
    tests/packet_timing.cpp
    src/main.cpp
    src/decoder/ffmpeg_d3d11va_decoder.cpp
    src/renderer/d3d11_renderer.cpp
    src/audio/sdl_opus_player.cpp
    src/input/input_handler.cpp
    src/network/webrtc_client.cpp
)

target_include_directories(eidolon_client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${FFMPEG_INCLUDE_DIRS}
)

target_link_libraries(eidolon_client PRIVATE
    eidolon_common
    LibDataChannel::LibDataChannel
    Opus::opus
    nlohmann_json::nlohmann_json
    $<TARGET_NAME_IF_EXISTS:SDL2::SDL2main>
    $<IF:$<TARGET_EXISTS:SDL2::SDL2>,SDL2::SDL2,SDL2::SDL2-static>
    ${FFMPEG_LIBRARIES}
    d3d11.lib
    dxgi.lib
    dxguid.lib
    imm32.lib
    version.lib
    winmm.lib
    avrt.lib
    d2d1.lib
    dwrite.lib
)

add_custom_command(TARGET eidolon_client POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "//tsclient/C/Users/alkrv/Desktop/Release"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:eidolon_client>
        "//tsclient/C/Users/alkrv/Desktop/Release/"
)

add_executable(stream_trace_test EXCLUDE_FROM_ALL tests/stream_trace.cpp)
target_include_directories(stream_trace_test PRIVATE include ../common/include)

add_executable(audio_queue_test EXCLUDE_FROM_ALL tests/audio_queue.cpp src/audio/sdl_opus_player.cpp)
target_include_directories(audio_queue_test PRIVATE include)
target_link_libraries(audio_queue_test PRIVATE Opus::opus
    $<IF:$<TARGET_EXISTS:SDL2::SDL2>,SDL2::SDL2,SDL2::SDL2-static>)

add_executable(rtp_reorder_test EXCLUDE_FROM_ALL tests/rtp_reorder.cpp)
target_include_directories(rtp_reorder_test PRIVATE include ../common/include)

add_executable(video_queue_test EXCLUDE_FROM_ALL tests/video_queue.cpp)
target_include_directories(video_queue_test PRIVATE include ../common/include)

add_executable(video_recovery_test EXCLUDE_FROM_ALL tests/video_recovery.cpp src/network/webrtc_client.cpp)
target_include_directories(video_recovery_test PRIVATE include)
target_link_libraries(video_recovery_test PRIVATE eidolon_common LibDataChannel::LibDataChannel nlohmann_json::nlohmann_json)

add_executable(mouse_capture_test EXCLUDE_FROM_ALL tests/mouse_capture.cpp src/input/input_handler.cpp)
target_include_directories(mouse_capture_test PRIVATE include ../common/include)
target_link_libraries(mouse_capture_test PRIVATE
    $<IF:$<TARGET_EXISTS:SDL2::SDL2>,SDL2::SDL2,SDL2::SDL2-static>)
