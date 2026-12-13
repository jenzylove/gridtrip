# GridTrip Linux build (docs/notes/linux-compare.md): the relay's real time
# path on Linux, for a measured comparison with QNX on the same hardware.
# Built by linux/build.sh. The QNX sources are compiled unchanged where they
# have no QNX only calls (the relay, the GOOSE layer, GOOSE authentication,
# the protection core); the rest are Linux copies under linux/src that say
# what they change at the top.
cmake_minimum_required(VERSION 3.20)
project(gridtrip_linux C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra -Werror=implicit-function-declaration -D_GNU_SOURCE)

set(GT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(GT_IEC61850_DIR "" CACHE PATH "libiec61850 build directory (linux/build.sh)")
set(GT_IEC61850_SRC "" CACHE PATH "libiec61850 source tree")

file(GLOB GT_CORE_SRC CONFIGURE_DEPENDS ${GT}/src/core/*.c)
add_library(gtcore STATIC ${GT_CORE_SRC})
target_include_directories(gtcore PUBLIC ${GT}/src/core)
target_link_libraries(gtcore PUBLIC m)

add_library(gt_iec61850 STATIC IMPORTED)
set_target_properties(gt_iec61850 PROPERTIES IMPORTED_LOCATION "${GT_IEC61850_DIR}/src/libiec61850.a")
add_library(gt_iechal STATIC IMPORTED)
set_target_properties(gt_iechal PROPERTIES IMPORTED_LOCATION "${GT_IEC61850_DIR}/hal/libhal.a")

# unchanged QNX sources + the Linux replacements for the QNX only ones
add_library(gtlinux STATIC
  ${GT}/src/qnx/common/gt_goose.c
  ${GT}/src/qnx/common/gt_gauth.c
  ${GT}/src/qnx/common/gt_inst.c
  ${GT}/src/qnx/common/gt_json.c
  src/gt_rt_linux.c
  src/gt_pulse_linux.c
  src/gt_rm_linux.c
  src/gt_secpol_linux.c)
target_include_directories(gtlinux PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/compat
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${GT}/src/qnx/common
  ${GT}/src/qnx/relay
  ${GT_IEC61850_DIR}/config
  ${GT_IEC61850_SRC}/src/common/inc
  ${GT_IEC61850_SRC}/src/goose
  ${GT_IEC61850_SRC}/src/sampled_values
  ${GT_IEC61850_SRC}/src/r_session
  ${GT_IEC61850_SRC}/hal/inc
  ${GT_IEC61850_SRC}/src/iec61850/inc
  ${GT_IEC61850_SRC}/src/mms/inc
  ${GT_IEC61850_SRC}/src/logging)
find_package(Threads REQUIRED)
target_link_libraries(gtlinux PUBLIC gtcore gt_iec61850 gt_iechal Threads::Threads m)

add_executable(gt-relay ${GT}/src/qnx/relay/gt_relay.c src/gt_relay_peer_linux.c src/gt_devpath_linux.c src/gt_rm_client.c)
add_executable(gt-plant src/gt_plant_linux.c)
add_executable(gt-breaker src/gt_breaker_linux.c)
foreach(p gt-relay gt-plant gt-breaker)
  target_link_libraries(${p} gtlinux)
endforeach()
# GOOSE authentication: every GOOSE frame passes __wrap_Ethernet_sendPacket, as on QNX
target_link_options(gt-relay PRIVATE -Wl,--wrap=Ethernet_sendPacket -Wl,--wrap=fopen)
target_link_options(gt-breaker PRIVATE -Wl,--wrap=Ethernet_sendPacket)

add_executable(gtctl src/gtctl.c src/gt_rm_client.c)
add_executable(gt-failover src/gt_failover_linux.c src/gt_rm_client.c)
add_executable(gt-keep ${GT}/src/qnx/failover/gt_keep.c)
add_executable(gt-load src/gt_load_linux.c)
target_link_libraries(gt-load Threads::Threads)
