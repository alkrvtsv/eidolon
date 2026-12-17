add_library(eidolon_common INTERFACE)

target_sources(eidolon_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/wlan_session.cpp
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
