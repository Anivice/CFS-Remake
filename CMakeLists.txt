cmake_minimum_required(VERSION 3.20)
project(CFS C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_C_STANDARD 23)
set(CFS_IMPLEMENT_VERSION "0.0.1")
set(CFS_STANDARD_VERSION "0.0.1")

# BUILD_WITH_TESTS     - Build the self-contained unit tests (see src/tests)
# BUILD_WITH_COMMAND   - Build the readline command utility and Shell
# BUILD_WITH_FUSE      - Build the FUSE adapter
# SANITIZER            - "address" or "thread" (Debug builds)
# USE_ADDITIONAL_FLAGS - Use additional compiler and linker flags for release builds
# NCURSES_CONFIGURE_ADDITIONAL_FLAGS     - ncurses additional configuration flags
# NCURSES_MAKE_ADDITIONAL_FLAGS          - ncurses additional make build flags
# NCURSES_MAKE_INSTALL_ADDITIONAL_FLAGS  - ncurses additional make install flags
# READLINE_MAKE_ADDITIONAL_FLAGS         - readline additional configuration flags
# READLINE_CONFIGURE_ADDITIONAL_FLAGS    - readline additional make build flags
# READLINE_MAKE_INSTALL_ADDITIONAL_FLAGS - readline additional make install flags
# CC_ADDITIONAL_OPTIONS                  - Use additional compiler flags for release builds
# LD_ADDITIONAL_OPTIONS                  - Use additional linker flags for release builds

# readline only supports Makefile
if (BUILD_WITH_COMMAND)
    message(STATUS "Build with readline support")
    find_program(MAKE_EXECUTABLE NAMES make gmake REQUIRED)
    include(ExternalProject)
    set(NCURSES_MAKE_ENTIRE "${MAKE_EXECUTABLE} ${NCURSES_MAKE_ADDITIONAL_FLAGS}")
    message(STATUS "NCRUSES: ${NCURSES_MAKE_ENTIRE}")
    ExternalProject_Add(NCURSES
            PREFIX              ${CMAKE_CURRENT_BINARY_DIR}/ncurses
            SOURCE_DIR          ${CMAKE_SOURCE_DIR}/src/NonCMake/ncurses-6.5
            INSTALL_DIR         ${CMAKE_CURRENT_BINARY_DIR}/ncurses/install
            CONFIGURE_COMMAND   <SOURCE_DIR>/configure --prefix=<INSTALL_DIR> ${NCURSES_CONFIGURE_ADDITIONAL_FLAGS}
            BUILD_COMMAND       /bin/sh -c "${NCURSES_MAKE_ENTIRE}"
            INSTALL_COMMAND     ${MAKE_EXECUTABLE} install ${NCURSES_MAKE_INSTALL_ADDITIONAL_FLAGS}
            INSTALL_BYPRODUCTS  <INSTALL_DIR>/lib/libncursesw.a
            TEST_COMMAND        ""
            INACTIVITY_TIMEOUT  15
            CONFIGURE_HANDLED_BY_BUILD ON
    )

    ExternalProject_Get_Property(NCURSES INSTALL_DIR)
    set(NCURSES_INCLUDE_DIR "${INSTALL_DIR}/include")
    set(NCURSES_LIB_DIR     "${INSTALL_DIR}/lib")
    file(MAKE_DIRECTORY "${NCURSES_INCLUDE_DIR}" "${NCURSES_LIB_DIR}")

    # Export to CMake
    add_library(ncurses::ncurses UNKNOWN IMPORTED)
    set_target_properties(ncurses::ncurses PROPERTIES
            IMPORTED_LOCATION             "${NCURSES_LIB_DIR}/libncursesw.a" # <= ncurses lib location
            INTERFACE_INCLUDE_DIRECTORIES "${NCURSES_INCLUDE_DIR}"
    )
    add_dependencies(ncurses::ncurses NCURSES)
    include_directories("${NCURSES_INCLUDE_DIR}/ncursesw")
    include_directories("${NCURSES_INCLUDE_DIR}")
    set(READLINE_MAKE_ENTIRE "${MAKE_EXECUTABLE} ${READLINE_MAKE_ADDITIONAL_FLAGS}")
    message(STATUS "READLINE: ${READLINE_MAKE_ENTIRE}")
    ExternalProject_Add(READLINE
            PREFIX              ${CMAKE_CURRENT_BINARY_DIR}/readline
            SOURCE_DIR          ${CMAKE_SOURCE_DIR}/src/NonCMake/readline-8.3
            INSTALL_DIR         ${CMAKE_CURRENT_BINARY_DIR}/readline/install
            CONFIGURE_COMMAND   <SOURCE_DIR>/configure --prefix=<INSTALL_DIR> --with-curses ${READLINE_CONFIGURE_ADDITIONAL_FLAGS}
            BUILD_COMMAND       /bin/sh -c "${READLINE_MAKE_ENTIRE}"
            INSTALL_COMMAND     ${MAKE_EXECUTABLE} install ${READLINE_MAKE_INSTALL_ADDITIONAL_FLAGS}
            INSTALL_BYPRODUCTS  <INSTALL_DIR>/lib/libhistory.a <INSTALL_DIR>/lib/libreadline.a <INSTALL_DIR>/lib/libreadline.so <INSTALL_DIR>/lib/libhistory.so
            TEST_COMMAND        ""
            INACTIVITY_TIMEOUT  15
            CONFIGURE_HANDLED_BY_BUILD ON
    )

    ExternalProject_Get_Property(READLINE INSTALL_DIR)
    set(READLINE_INCLUDE_DIR "${INSTALL_DIR}/include")
    set(READLINE_LIB_DIR     "${INSTALL_DIR}/lib")
    file(MAKE_DIRECTORY "${READLINE_INCLUDE_DIR}" "${READLINE_LIB_DIR}")

    # Export to CMake
    add_library(readline::readline UNKNOWN IMPORTED)
    set_target_properties(readline::readline PROPERTIES
            IMPORTED_LOCATION               "${READLINE_LIB_DIR}/libhistory.a"
            IMPORTED_LOCATION               "${READLINE_LIB_DIR}/libreadline.a"
            INTERFACE_INCLUDE_DIRECTORIES   "${READLINE_INCLUDE_DIR}"
    )
    add_dependencies(readline::readline READLINE)
    add_dependencies(READLINE NCURSES)
    include_directories("${READLINE_INCLUDE_DIR}/readline")
    include_directories("${READLINE_INCLUDE_DIR}")

endif ()

include_directories(src/include)
if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
    add_compile_definitions(__DEBUG__=1)
    add_compile_definitions(CFS_DEBUG=1)
else ()
    add_compile_definitions(CFS_DEBUG=0)
endif ()

add_compile_definitions(
        CFS_IMPLEMENT_VERSION="${CFS_IMPLEMENT_VERSION}"
        CFS_STANDARD_VERSION="${CFS_STANDARD_VERSION}"
)

find_program(XXD_EXEC xxd   REQUIRED)
find_program(SED_EXEC sed   REQUIRED)
find_program(GREP_EXEC grep REQUIRED)
find_program(CAT_EXEC cat   REQUIRED)
function(generate_from_resource_file RES SRC_FILE HEADER XXD_NAME)
    set(_in   "${CMAKE_SOURCE_DIR}/src/res/${RES}")
    set(_outc "${CMAKE_BINARY_DIR}/${SRC_FILE}")
    set(_outh "${CMAKE_BINARY_DIR}/${HEADER}")

    add_custom_target(${RES} ALL
            BYPRODUCTS  "${_outc}" "${_outh}"
            COMMAND "${CMAKE_SOURCE_DIR}/script/gen_header.sh" "${_outc}" "${_outh}" "${XXD_NAME}" "${_in}"
            DEPENDS "${_in}"
            COMMENT "Generating ${SRC_FILE} and ${HEADER}..."
            VERBATIM
    )

    file(TOUCH "${CMAKE_BINARY_DIR}/${SRC_FILE}")
    file(TOUCH "${CMAKE_BINARY_DIR}/${HEADER}")
endfunction()

generate_from_resource_file(version.txt version.cpp version.h version_text)
generate_from_resource_file(cfs.command.readline cfs_command.cpp cfs_command.h cfs_command_source)

# ───────────────────────────── dependencies ─────────────────────────────
add_subdirectory(src/lz4-1.10.0/build/cmake)
include_directories(src/lz4-1.10.0/lib)

# ───────────────────────────── core library ──────────────────────────────
# Everything needed to understand a CFS volume. No terminal, no readline, no CLI.
add_library(cfs_core STATIC
        src/backtracer/error.cpp                src/include/error.h
        src/misc/color.cpp                      src/include/colors.h
        src/misc/utils.cpp                      src/include/utils.h
        src/misc/execute.cpp                    src/include/execute.h
        src/misc/logger.cpp                     src/include/logger.h
        src/cfs/mapped_file.cpp                 src/include/mapped_file.h
        src/cfs/memory_volume.cpp               src/include/memory_volume.h
        src/cfs/mmap_volume.cpp                 src/include/mmap_volume.h
        src/cfs/bitmap.cpp                      src/include/bitmap.h
        src/cfs/path.cpp                        src/include/path.h
        src/cfs/block_bitmap.cpp                src/include/block_bitmap.h
        src/cfs/journal.cpp                     src/include/journal.h
        src/cfs/block_attribute_table.cpp       src/include/block_attribute_table.h
        src/cfs/block_allocator.cpp             src/include/block_allocator.h
        src/cfs/volume.cpp                      src/include/volume.h
        src/include/volume_storage.h
        src/cfs/format.cpp                      src/include/format.h
        src/cfs/maintenance.cpp                 src/include/maintenance.h
        src/cfs/inode_data.cpp                  src/include/inode_data.h
        src/cfs/inode.cpp                       src/include/inode.h
        src/cfs/filesystem.cpp                  src/include/filesystem.h
        src/misc/args.cpp                       src/include/args.h
        ${CMAKE_BINARY_DIR}/version.cpp         ${CMAKE_BINARY_DIR}/version.h
)
add_library(cfs::core ALIAS cfs_core)
target_include_directories(cfs_core PUBLIC "${CMAKE_SOURCE_DIR}/src/include" "${CMAKE_BINARY_DIR}")
target_link_libraries(cfs_core PUBLIC atomic lz4_static)
add_dependencies(cfs_core version.txt)

# ───────────────────────────── CLI layer ────────────────────────────────
# The command template is plain data and is always built. The readline based
# shell is only added when the readline command utility is requested.
add_library(cfs_cli STATIC
        src/cfs/command_template.cpp            src/include/command_template.h
        ${CMAKE_BINARY_DIR}/cfs_command.cpp     ${CMAKE_BINARY_DIR}/cfs_command.h
)
add_library(cfs::cli ALIAS cfs_cli)
target_include_directories(cfs_cli PUBLIC "${CMAKE_SOURCE_DIR}/src/include" "${CMAKE_BINARY_DIR}")
target_link_libraries(cfs_cli PUBLIC cfs_core)
add_dependencies(cfs_cli cfs.command.readline)
if (BUILD_WITH_COMMAND)
    target_sources(cfs_cli PRIVATE
            src/cfs/shell.cpp               src/include/shell.h
            src/cfs/line_editor.cpp         src/include/line_editor.h
    )
    target_compile_definitions(cfs_cli PUBLIC CFS_COMMAND_UTILITY=1)
    target_include_directories(cfs_cli PUBLIC "${READLINE_INCLUDE_DIR}" "${NCURSES_INCLUDE_DIR}")
    target_link_libraries(cfs_cli PUBLIC readline::readline ncurses::ncurses)
endif ()

# ───────────────────────────── deliverables ──────────────────────────────
add_executable(cfs
        src/main.cpp
        src/include/routes.h
        src/bin/fsck.cpp src/bin/mkfs.cpp src/bin/mount.cpp
)
target_include_directories(cfs PRIVATE "${CMAKE_BINARY_DIR}")
target_link_libraries(cfs PRIVATE cfs::cli cfs::core)

if (BUILD_WITH_FUSE OR CFS_BUILD_WITH_FUSE OR BUILD_WITH_FUSE)
    message(STATUS "Build with FUSE")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBFUSE REQUIRED fuse3)
    target_compile_definitions(cfs PRIVATE "_FILE_OFFSET_BITS=64" "CFS_COMPILE_FUSE=1" "__USE_FILE_OFFSET64=1")
    target_include_directories(cfs PRIVATE ${LIBFUSE_INCLUDE_DIRS})
    target_compile_options(cfs PRIVATE ${LIBFUSE_CFLAGS_OTHER})
    target_link_libraries(cfs PRIVATE ${LIBFUSE_LIBRARIES})
endif ()

function(add_link LINK)
    add_custom_target(utility_links_${LINK} ALL
            DEPENDS cfs
            COMMAND ${CMAKE_COMMAND} -E create_symlink cfs ${LINK}.cfs
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            COMMENT "Creating utility link ${LINK}"
            BYPRODUCTS ${LINK}.cfs
    )
endfunction()
add_link(fsck)
add_link(mkfs)
add_link(mount)

add_executable(snapshot src/bin/snapshot.c)
add_dependencies(cfs snapshot)

# ───────────────────────────── build modes ───────────────────────────────
if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(cfs_core PUBLIC DEBUG=1 __DEBUG__=1 CFS_DEBUG=1)
else ()
    target_compile_definitions(cfs_core PUBLIC DEBUG=0 CFS_DEBUG=0)
endif ()

function(cfs_apply_sanitizer target)
    if (CMAKE_BUILD_TYPE STREQUAL "Debug" AND SANITIZER STREQUAL "address")
        target_compile_options(${target} PRIVATE -fsanitize=address -fsanitize=undefined)
        target_link_options(${target} PRIVATE -fsanitize=address -fsanitize=undefined)
    elseif (CMAKE_BUILD_TYPE STREQUAL "Debug" AND SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE -fsanitize=thread)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif ()
endfunction()
cfs_apply_sanitizer(cfs_core)
cfs_apply_sanitizer(cfs_cli)
cfs_apply_sanitizer(cfs)

if (USE_ADDITIONAL_FLAGS)
    foreach (target cfs_core cfs_cli cfs)
        target_compile_options(${target} PRIVATE -O3 -fomit-frame-pointer -fstrict-aliasing -fdata-sections -ffunction-sections)
        target_link_options(${target} PRIVATE -O3 -Wl,--gc-sections)
    endforeach ()
endif ()

# ───────────────────────────── tests ──────────────────────────────────────
enable_testing()
if (BUILD_WITH_TESTS)
    message(STATUS "Build with unit tests")
    add_subdirectory(src/tests)
endif ()
