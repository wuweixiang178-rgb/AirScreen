cmake_minimum_required(VERSION 3.20)
project(AirScreen VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Baseline: Windows 10 RTM (Build 10240+); runtime feature probes unlock Win10 1607..Win11 24H2 capabilities
if(WIN32)
    add_compile_definitions(
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A000000
    )
    if(MSVC)
        add_compile_options(/W4 /MP /utf-8 /EHsc /permissive-)
    endif()
endif()

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)

# ------------------------------------------------------------------------------
# 1. Portable Protocol, Bitstream & Frame Assembler Library (Cross-Platform Testable)
# ------------------------------------------------------------------------------
add_library(airscreen-protocol STATIC
    src/network/frame_assembler.cpp
    src/media/h264_sps_rewriter.cpp
)
target_include_directories(airscreen-protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ------------------------------------------------------------------------------
# 2. Windows Native Core Engine DLL (airscreen-core.dll)
# ------------------------------------------------------------------------------
if(WIN32)
    set(AIRSCREEN_CORE_SOURCES
        src/driver/parsec_vdd_backend.cpp
        src/driver/airscreen_idd_backend.cpp
        src/driver/display_topology.cpp
        src/driver/mock_driver_backend.cpp
        src/media/dxgi_capturer.cpp
        src/media/d3d11_video_processor.cpp
        src/media/mf_h264_encoder.cpp
        src/media/client_video_pipeline.cpp
        src/network/lan_discovery.cpp
        src/network/network_engine.cpp
        src/input/km_share_engine.cpp
        src/core/host_session.cpp
        src/core/client_session.cpp
        src/core/airscreen_core_capi.cpp
    )

    add_library(airscreen-core SHARED ${AIRSCREEN_CORE_SOURCES})
    target_compile_definitions(airscreen-core PRIVATE AIRSCREEN_CORE_EXPORTS)
    target_link_libraries(airscreen-core PRIVATE
        airscreen-protocol
        d3d11
        dxgi
        dcomp
        d2d1
        dwrite
        mfplat
        mfuuid
        mfreadwrite
        wmcodecdspuuid
        strmiids
        setupapi
        cfgmgr32
        ws2_32
        iphlpapi
        dwmapi
        avrt
        shcore
        user32
        gdi32
        advapi32
    )

    # Phase 0 / Component Verification CLI Tools
    add_executable(poc-driver-cli tests/poc_driver_cli.cpp)
    target_link_libraries(poc-driver-cli PRIVATE airscreen-core)

    add_executable(poc-media-loopback tests/poc_media_loopback.cpp)
    target_link_libraries(poc-media-loopback PRIVATE airscreen-core)

    add_executable(poc-net-loopback tests/poc_net_loopback.cpp)
    target_link_libraries(poc-net-loopback PRIVATE airscreen-core)

    add_executable(test-media-quality
        tests/test_media_quality.cpp
        src/media/d3d11_video_processor.cpp
        src/media/mf_h264_encoder.cpp
        src/media/client_video_pipeline.cpp
    )
    target_include_directories(test-media-quality PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/media)
    target_link_libraries(test-media-quality PRIVATE
        airscreen-core
        airscreen-protocol
        d3d11
        dxgi
        dcomp
        d2d1
        dwrite
        mfplat
        mfuuid
        mfreadwrite
        wmcodecdspuuid
        strmiids
        avrt
        user32
        gdi32
    )
endif()

# Portable Unit Test Suite (Runs on both Windows and Linux CI)
add_executable(test-core-portable tests/test_core_portable.cpp)
target_link_libraries(test-core-portable PRIVATE airscreen-protocol)
enable_testing()
add_test(NAME AirScreenPortableTests COMMAND test-core-portable)
