cmake_minimum_required(VERSION 3.20)
project(EidolonStream LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/W4 /WX /permissive- /Zc:preprocessor /utf-8)
endif()

add_subdirectory(common)
add_subdirectory(host)
add_subdirectory(client)

enable_testing()
set(eidolon_tests
    signaling_reconnect_test
    desktop_frame_test video_rates_test nvenc_rates_test frame_pacer_test input_watchdog_test audio_capture_test
    stream_trace_test audio_queue_test rtp_reorder_test video_queue_test video_recovery_test mouse_capture_test
)
foreach(test_target IN LISTS eidolon_tests)
    add_test(NAME ${test_target} COMMAND ${test_target})
    set_tests_properties(${test_target} PROPERTIES TIMEOUT 60)
endforeach()

# Compile the static assertions without building or deploying either application.
add_library(format_checks OBJECT EXCLUDE_FROM_ALL
    common/tests/protocol_format.cpp
    client/tests/frame_history.cpp
    client/tests/packet_timing.cpp
)
target_include_directories(format_checks PRIVATE common/include client/include)
add_custom_target(check
    COMMAND "${CMAKE_CTEST_COMMAND}" -C "$<CONFIG>" --output-on-failure --no-tests=error
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    USES_TERMINAL VERBATIM
)
add_dependencies(check format_checks ${eidolon_tests})
