add_library(eidolon_common INTERFACE)

target_sources(eidolon_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/signaling_client.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/wlan_session.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/wlan_trace.cpp
)

target_include_directories(eidolon_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(eidolon_common INTERFACE
    avrt.lib
    iphlpapi.lib
    wlanapi.lib
    ws2_32.lib
)

find_package(LibDataChannel CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
add_executable(signaling_reconnect_test EXCLUDE_FROM_ALL tests/signaling_reconnect.cpp src/signaling_client.cpp)
target_include_directories(signaling_reconnect_test PRIVATE include)
target_link_libraries(signaling_reconnect_test PRIVATE LibDataChannel::LibDataChannel nlohmann_json::nlohmann_json ws2_32.lib)
