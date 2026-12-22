# SPDX-License-Identifier: GPL-3.0-only
# wembley-manager: maintenance and configuration tool for Wembley units (C++20, Qt 6).
#
#   cmake -S tools/manager -B out/manager -G Ninja && cmake --build out/manager
#   ctest --test-dir out/manager
#
# The flash agent runs on the units, so it is cross-built for them first
# (tools/flash/build.sh) and built into the tool as a resource.
cmake_minimum_required(VERSION 3.21)
project(wembley-manager LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Network Test)
find_package(ZLIB REQUIRED)
qt_standard_project_setup()

get_filename_component(WEMBLEY_REPO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(WEMBLEY_FLASH_AGENT "${WEMBLEY_REPO_DIR}/out/flash/flash-agent" CACHE FILEPATH
    "flash agent cross-built for the unit by tools/flash/build.sh")
if(NOT EXISTS "${WEMBLEY_FLASH_AGENT}")
    message(FATAL_ERROR "${WEMBLEY_FLASH_AGENT} missing: build it with tools/flash/build.sh")
endif()

add_compile_options(-Wall -Wextra)

add_library(wembley-core STATIC
    core/flashplan.cpp core/flashplan.h
    core/safeimage.cpp core/safeimage.h   # standard C++ and zlib only, see cli/check_image.cpp
    core/norpatch.cpp core/norpatch.h
    core/upd.cpp core/upd.h               # standard C++ only
    core/ssh.cpp core/ssh.h
    core/unitstatus.cpp core/unitstatus.h
    core/unitconfig.cpp core/unitconfig.h
    core/snapcast.cpp core/snapcast.h
    core/flasher.cpp core/flasher.h)
target_include_directories(wembley-core PUBLIC core)
target_link_libraries(wembley-core PUBLIC Qt6::Core Qt6::Network ZLIB::ZLIB)
target_compile_definitions(wembley-core PUBLIC QT_NO_CAST_FROM_ASCII)

# The agent as a resource, under the fixed name the tool opens (:/flash-agent).
configure_file("${WEMBLEY_FLASH_AGENT}" "${CMAKE_CURRENT_BINARY_DIR}/agent/flash-agent" COPYONLY)

qt_add_executable(wembley-manager-cli cli/main.cpp)
target_link_libraries(wembley-manager-cli PRIVATE wembley-core)
target_compile_definitions(wembley-manager-cli PRIVATE WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
qt_add_resources(wembley-manager-cli agent
    PREFIX "/"
    BASE "${CMAKE_CURRENT_BINARY_DIR}/agent"
    FILES "${CMAKE_CURRENT_BINARY_DIR}/agent/flash-agent")

# The window. Optional: without Qt Widgets only the command line tool is built.
find_package(Qt6 6.5 QUIET COMPONENTS Widgets Concurrent)
if(Qt6Widgets_FOUND AND Qt6Concurrent_FOUND)
    qt_add_executable(wembley-manager gui/main.cpp gui/mainwindow.cpp gui/mainwindow.h
        gui/discoverdialog.cpp gui/discoverdialog.h gui/settingsdialog.cpp gui/settingsdialog.h)
    target_link_libraries(wembley-manager PRIVATE wembley-core Qt6::Widgets Qt6::Concurrent)
    target_compile_definitions(wembley-manager PRIVATE WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
    set_target_properties(wembley-manager PROPERTIES AUTOMOC ON)
    qt_add_resources(wembley-manager agent
        PREFIX "/"
        BASE "${CMAKE_CURRENT_BINARY_DIR}/agent"
        FILES "${CMAKE_CURRENT_BINARY_DIR}/agent/flash-agent")
    qt_add_executable(test-settingsdialog tests/test_settingsdialog.cpp gui/settingsdialog.cpp gui/settingsdialog.h)
    target_include_directories(test-settingsdialog PRIVATE gui)
    target_link_libraries(test-settingsdialog PRIVATE wembley-core Qt6::Widgets Qt6::Test)
    set_target_properties(test-settingsdialog PROPERTIES AUTOMOC ON)
    add_test(NAME settingsdialog COMMAND test-settingsdialog)
else()
    message(STATUS "Qt6 Widgets or Concurrent not found: not building the wembley-manager window")
endif()

# Bench: the serial console test (Linux, termios; needs the unit and its console cable).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    qt_add_executable(wembley-console-test bench/console_test.cpp)
    target_link_libraries(wembley-console-test PRIVATE wembley-core)
endif()

# The standalone check the kernel build uses (tools/ramboot/build-check.sh builds the same).
add_executable(check-safe-image cli/check_image.cpp core/safeimage.cpp)
target_include_directories(check-safe-image PRIVATE core)
target_link_libraries(check-safe-image PRIVATE ZLIB::ZLIB)

enable_testing()
qt_add_executable(test-flashplan tests/test_flashplan.cpp)
target_link_libraries(test-flashplan PRIVATE wembley-core Qt6::Test)
add_test(NAME flashplan COMMAND test-flashplan)

qt_add_executable(test-norpatch tests/test_norpatch.cpp)
target_link_libraries(test-norpatch PRIVATE wembley-core Qt6::Test)
target_compile_definitions(test-norpatch PRIVATE WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
add_test(NAME norpatch COMMAND test-norpatch)

qt_add_executable(test-unitstatus tests/test_unitstatus.cpp)
target_link_libraries(test-unitstatus PRIVATE wembley-core Qt6::Test)
add_test(NAME unitstatus COMMAND test-unitstatus)
qt_add_executable(test-ssh tests/test_ssh.cpp)
target_link_libraries(test-ssh PRIVATE wembley-core Qt6::Test)
add_test(NAME ssh COMMAND test-ssh)
qt_add_executable(test-unitconfig tests/test_unitconfig.cpp)
target_link_libraries(test-unitconfig PRIVATE wembley-core Qt6::Test)
target_compile_definitions(test-unitconfig PRIVATE WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
add_test(NAME unitconfig COMMAND test-unitconfig)
qt_add_executable(test-snapcast tests/test_snapcast.cpp)
target_link_libraries(test-snapcast PRIVATE wembley-core Qt6::Test)
add_test(NAME snapcast COMMAND test-snapcast)

qt_add_executable(test-upd tests/test_upd.cpp)
target_link_libraries(test-upd PRIVATE wembley-core Qt6::Test)
target_compile_definitions(test-upd PRIVATE WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
add_test(NAME upd COMMAND test-upd)

# The rootfs boot and network scripts (tools/rootfs) against stubbed commands.
get_filename_component(WEMBLEY_ROOTFS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../rootfs" ABSOLUTE)
qt_add_executable(test-wembley-boot ../rootfs/test_wembley_boot.cpp)
target_link_libraries(test-wembley-boot PRIVATE Qt6::Core Qt6::Test)
target_compile_definitions(test-wembley-boot PRIVATE WEMBLEY_ROOTFS_DIR="${WEMBLEY_ROOTFS_DIR}"
                           WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
add_test(NAME wembley-boot COMMAND test-wembley-boot)

# The C host tests, so one ctest runs every host test. Plain C, no Qt.
enable_language(C)
function(wembley_c_test name)
    add_executable(${name} ${ARGN})
    set_target_properties(${name} PROPERTIES C_STANDARD 11 C_EXTENSIONS ON AUTOMOC OFF)
    target_compile_options(${name} PRIVATE -Wno-unused-function)
    add_test(NAME ${name} COMMAND ${name})
endfunction()
set(TOOLS "${CMAKE_CURRENT_SOURCE_DIR}/..")
wembley_c_test(amp-state "${TOOLS}/audio/test_amp_state.c" "${TOOLS}/audio/amp_state.c")
wembley_c_test(amp-exec "${TOOLS}/audio/test_amp_exec.c" "${TOOLS}/audio/amp_exec.c" "${TOOLS}/audio/amp_state.c")
wembley_c_test(flash-agent "${TOOLS}/flash/test_flash_agent.c")
wembley_c_test(wembley-ptable "${TOOLS}/flash/test_wembley_ptable.c")
# tools/mtd is not in the public tree.
if(EXISTS "${TOOLS}/mtd/test_jffs2_prep.c")
    wembley_c_test(jffs2-prep "${TOOLS}/mtd/test_jffs2_prep.c")
    wembley_c_test(restore-mdp-submodel "${TOOLS}/mtd/test_restore_mdp_submodel.c")
endif()
add_executable(frontpanel-alsa "${TOOLS}/audio/frontpanel-alsa.c")
set_target_properties(frontpanel-alsa PROPERTIES C_STANDARD 11 C_EXTENSIONS ON AUTOMOC OFF)
add_test(NAME frontpanel-alsa COMMAND frontpanel-alsa --self-test)
add_test(NAME si2-builder COMMAND sh "${TOOLS}/audio/si2-builder-test.sh")

qt_add_executable(test-safeimage tests/test_safeimage.cpp)
target_link_libraries(test-safeimage PRIVATE wembley-core Qt6::Test)
target_compile_definitions(test-safeimage PRIVATE WEMBLEY_REPO_DIR="${WEMBLEY_REPO_DIR}")
add_test(NAME safeimage COMMAND test-safeimage)
