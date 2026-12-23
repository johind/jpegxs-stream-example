if(JXS_BUILD_INTEROP_TESTS)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GST REQUIRED IMPORTED_TARGET gstreamer-app-1.0 gstreamer-sdp-1.0 gio-2.0)

    add_executable(gstreamer_depay gstreamer_depay.c)
    set_target_properties(gstreamer_depay PROPERTIES
        C_STANDARD 17 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_compile_options(gstreamer_depay PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(gstreamer_depay PRIVATE PkgConfig::GST)
    add_dependencies(gstreamer_depay jxs-send)
    add_test(NAME gstreamer-depay COMMAND gstreamer_depay $<TARGET_FILE:jxs-send>)
    set_tests_properties(gstreamer-depay PROPERTIES TIMEOUT 15)
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(receiver_cases local reorder loss gaps capture-failure mismatch sdp multicast)
if(JXS_BUILD_INTEROP_TESTS)
    list(APPEND receiver_cases gstreamer)
endif()
foreach(case IN LISTS receiver_cases)
    add_test(NAME receiver-${case} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/loopback.py" ${case}
        $<TARGET_FILE:jxs-send> $<TARGET_FILE:jxs-receive>)
    set_tests_properties(receiver-${case} PROPERTIES TIMEOUT 20)
endforeach()
foreach(case wire addresses unreachable pacing rate raw-hd uhd)
    add_test(NAME sender-${case} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/loopback.py" ${case}
        $<TARGET_FILE:jxs-send> $<TARGET_FILE:jxs-receive>)
    set_tests_properties(sender-${case} PROPERTIES TIMEOUT 20)
endforeach()
