cmake_minimum_required(VERSION 3.28)
project(jpegxs_stream_example LANGUAGES C)

option(JXS_BUILD_TESTS "Register the loopback tests" OFF)
option(JXS_BUILD_INTEROP_TESTS "Build the GStreamer interoperability tests" OFF)

# To build against a local checkout, set FETCHCONTENT_SOURCE_DIR_LIBRTP, _LIBJXSV, or _SVT_JPEG_XS.
include(FetchContent)
FetchContent_Declare(librtp EXCLUDE_FROM_ALL GIT_SHALLOW ON GIT_TAG v0.1.0
    GIT_REPOSITORY https://github.com/johind/librtp.git)
FetchContent_Declare(libjxsv EXCLUDE_FROM_ALL GIT_SHALLOW ON GIT_TAG v0.2.0
    GIT_REPOSITORY https://github.com/johind/libjxsv.git)
FetchContent_Declare(svt_jpeg_xs EXCLUDE_FROM_ALL GIT_SHALLOW ON GIT_TAG v0.10.0
    GIT_REPOSITORY https://github.com/OpenVisualCloud/SVT-JPEG-XS.git)
block()
    set(CMAKE_COMPILE_WARNING_AS_ERROR OFF)
    set(BUILD_TESTING OFF)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries")
    set(BUILD_APPS OFF CACHE BOOL "Build the SVT-JPEG-XS applications")
    set(CMAKE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/svt" CACHE PATH "SVT-JPEG-XS output")
    FetchContent_MakeAvailable(librtp libjxsv svt_jpeg_xs)
endblock()
FetchContent_GetProperties(svt_jpeg_xs SOURCE_DIR SVT_JPEG_XS_DIR)
find_package(Threads REQUIRED)

foreach(program jxs-send jxs-receive)
    add_executable(${program} ${program}.c)
    set_target_properties(${program} PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    # The multicast socket options come from BSD, not POSIX.
    target_compile_definitions(${program} PRIVATE _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE
        _DARWIN_C_SOURCE)
    target_compile_options(${program} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    target_include_directories(${program} SYSTEM PRIVATE "${SVT_JPEG_XS_DIR}/Source/API")
    target_link_libraries(${program} PRIVATE SvtJpegxsLib jxsv::jxsv rtp::rtp Threads::Threads)
endforeach()

if(JXS_BUILD_TESTS OR JXS_BUILD_INTEROP_TESTS)
    enable_testing()
    add_subdirectory(tests/interop)
endif()
