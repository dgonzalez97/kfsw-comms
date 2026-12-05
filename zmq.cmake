# Linux host dependency, linked into native_sim's final runner.
find_package(PkgConfig REQUIRED)
pkg_check_modules(KFSW_ZMQ REQUIRED libzmq)
if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "KFSW_CSP_ZMQ requires a Linux host")
endif()
find_path(KFSW_ZMQ_HEADER_DIR zmq.h HINTS ${KFSW_ZMQ_INCLUDE_DIRS} REQUIRED)
configure_file("${KFSW_ZMQ_HEADER_DIR}/zmq.h"
    "${CMAKE_CURRENT_BINARY_DIR}/zmq/include/zmq.h" COPYONLY)
get_target_property(kfsw_csp_binary csp BINARY_DIR)
get_target_property(kfsw_csp_source csp SOURCE_DIR)
# libcsp's Zephyr module does not select its POSIX-only ZMQ source. Build that
# maintained source here with a private generated configuration; no fork edits.
file(READ "${kfsw_csp_binary}/include/csp/autoconfig.h" kfsw_zmq_config)
string(REPLACE "#define CSP_HAVE_LIBZMQ 0" "#define CSP_HAVE_LIBZMQ 1"
    kfsw_zmq_config "${kfsw_zmq_config}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/zmq/include/csp/autoconfig.h"
    "#pragma once\n${kfsw_zmq_config}")
add_library(kfsw_zmq_driver OBJECT
    "${kfsw_csp_source}/src/interfaces/csp_if_zmqhub.c")
target_include_directories(kfsw_zmq_driver BEFORE PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/zmq/include"
    "${kfsw_csp_source}/include" ${KFSW_ZMQ_INCLUDE_DIRS})
target_compile_definitions(kfsw_zmq_driver PRIVATE
    pthread_create=kfsw_zmq_thread_create
    zmq_msg_recv=kfsw_zmq_recv)
target_link_libraries(kfsw_zmq_driver PRIVATE zephyr_interface)
add_dependencies(kfsw_zmq_driver zephyr_generated_headers)
target_link_libraries(csp PRIVATE kfsw_zmq_driver)
set_property(TARGET native_simulator APPEND PROPERTY RUNNER_LINK_LIBRARIES
    ${KFSW_ZMQ_LINK_LIBRARIES})
