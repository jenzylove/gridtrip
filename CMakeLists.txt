cmake_minimum_required(VERSION 3.20)
project(gridtrip C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra -Werror=implicit-function-declaration)

# Core: pure C, no OS specifics. Same sources build for host and QNX.
file(GLOB GT_CORE_SRC CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/core/*.c)
add_library(gtcore STATIC ${GT_CORE_SRC})
target_include_directories(gtcore PUBLIC ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(gtcore PUBLIC m)

# Host tools and tests
option(GT_BUILD_TESTS "Build unit tests and the scenario runner" ON)
if(GT_BUILD_TESTS)
  enable_testing()
  file(GLOB GT_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/test_*.c)
  foreach(t ${GT_TESTS})
    get_filename_component(n ${t} NAME_WE)
    add_executable(${n} ${t})
    target_link_libraries(${n} gtcore)
    add_test(NAME ${n} COMMAND ${n})
  endforeach()
  if(EXISTS ${CMAKE_SOURCE_DIR}/tools/gt_scenarios.c)
    add_executable(gt_scenarios ${CMAKE_SOURCE_DIR}/tools/gt_scenarios.c)
    target_link_libraries(gt_scenarios gtcore)
  endif()
endif()

# Front panel server (QNX, or the host for development)
option(GT_BUILD_PANEL_HOST "Build gt-panel on the host for development" OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "QNX" OR GT_BUILD_PANEL_HOST)
  add_subdirectory(src/qnx/panel)
endif()

# QNX runtime (docs/SPEC_RUNTIME.md): gt-plant, gt-relay, gt-breaker.
# Only when cross building for QNX; host builds above are unchanged.
#   GT_IEC61850_DIR  the build-qnx-<arch> directory made by port/build.sh
#   GT_IEC61850_SRC  its source tree (default: the parent of GT_IEC61850_DIR)
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  set(GT_IEC61850_DIR "" CACHE PATH "libiec61850 build directory from port/build.sh (build-qnx-<arch>)")
  if(NOT EXISTS "${GT_IEC61850_DIR}/src/libiec61850.a")
    message(FATAL_ERROR "GT_IEC61850_DIR must point at a libiec61850 build-qnx-<arch> directory (run port/build.sh)")
  endif()
  get_filename_component(_gt_iec_src_default "${GT_IEC61850_DIR}/.." ABSOLUTE)
  set(GT_IEC61850_SRC "${_gt_iec_src_default}" CACHE PATH "libiec61850 source tree")

  add_library(gt_iec61850 STATIC IMPORTED)
  set_target_properties(gt_iec61850 PROPERTIES IMPORTED_LOCATION "${GT_IEC61850_DIR}/src/libiec61850.a")
  add_library(gt_iechal STATIC IMPORTED)
  set_target_properties(gt_iechal PROPERTIES IMPORTED_LOCATION "${GT_IEC61850_DIR}/hal/libhal.a")

  file(GLOB GT_QNX_COMMON_SRC CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/qnx/common/*.c)
  add_library(gtqnx STATIC ${GT_QNX_COMMON_SRC})
  target_include_directories(gtqnx PUBLIC
    ${CMAKE_SOURCE_DIR}/src/qnx/common
    ${GT_IEC61850_DIR}/config
    ${GT_IEC61850_SRC}/src/common/inc
    ${GT_IEC61850_SRC}/src/goose
    ${GT_IEC61850_SRC}/src/sampled_values
    ${GT_IEC61850_SRC}/src/r_session
    ${GT_IEC61850_SRC}/hal/inc
    ${GT_IEC61850_SRC}/src/iec61850/inc
    ${GT_IEC61850_SRC}/src/mms/inc
    ${GT_IEC61850_SRC}/src/logging)
  target_link_libraries(gtqnx PUBLIC gtcore gt_iec61850 gt_iechal slog2 socket secpol m)

  foreach(p plant relay breaker)
    file(GLOB _src CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/qnx/${p}/*.c)
    add_executable(gt-${p} ${_src})
    target_link_libraries(gt-${p} gtqnx)
  endforeach()
  # gt-ied: the relay's IEC 61850 MMS server (read only), a process of its own
  # that reads the relay and breaker nodes (src/qnx/ied/gt_ied.c)
  add_executable(gt-ied ${CMAKE_SOURCE_DIR}/src/qnx/ied/gt_ied.c)
  target_link_libraries(gt-ied gtqnx)
  # GOOSE authentication (src/qnx/common/gt_gauth.h): every GOOSE frame
  # libiec61850 sends passes through __wrap_Ethernet_sendPacket, which signs it.
  target_link_options(gt-relay PRIVATE -Wl,--wrap=Ethernet_sendPacket)
  target_link_options(gt-breaker PRIVATE -Wl,--wrap=Ethernet_sendPacket)
endif()

# gt-attack: runs the attacks S1 to S5 of docs/SECURITY.md from whatever
# security type it is started as and prints what the system allowed.
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  add_executable(gt-attack ${CMAKE_SOURCE_DIR}/src/qnx/attack/gt_attack.c)
  target_link_libraries(gt-attack secpol socket)
  # standby relay tests: gt-failover kills a relay and times the takeover,
  # gt-keep restarts a process when it dies
  add_executable(gt-failover ${CMAKE_SOURCE_DIR}/src/qnx/failover/gt_failover.c)
  add_executable(gt-keep ${CMAKE_SOURCE_DIR}/src/qnx/failover/gt_keep.c)
endif()
