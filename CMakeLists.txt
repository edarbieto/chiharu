cmake_minimum_required(VERSION 3.13)

# Switch only for now. borealis' toolchain file pulls in devkitPro's
# Switch.cmake, so it has to run before project().
set(PLATFORM_SWITCH ON CACHE BOOL "" FORCE)
set(BOREALIS_LIBRARY ${CMAKE_CURRENT_SOURCE_DIR}/library/borealis/library)
include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)
include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

project(chiharu VERSION 0.1.0 LANGUAGES C CXX)

add_subdirectory(${BOREALIS_LIBRARY})

add_executable(chiharu
    shell/main.cpp
    # libnx service init/exit hooks that borealis' Switch platform expects.
    ${BOREALIS_LIBRARY}/lib/platforms/switch/switch_wrapper.c
)
set_target_properties(chiharu PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_options(chiharu PRIVATE -ffunction-sections -fdata-sections)
target_link_libraries(chiharu PRIVATE borealis)

# romfs is assembled in the build tree: only the borealis assets the library
# itself loads (hints, system icons, material icons). The font comes from the
# system shared font, so it is left out.
set(BOREALIS_RES ${CMAKE_CURRENT_SOURCE_DIR}/library/borealis/resources)
set(ROMFS_DIR ${CMAKE_BINARY_DIR}/romfs)

if (USE_DEKO3D)
    gen_dksh(${ROMFS_DIR}/shaders)
endif ()

add_custom_target(chiharu.nro ALL DEPENDS chiharu
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${BOREALIS_RES}/i18n ${ROMFS_DIR}/i18n
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${BOREALIS_RES}/img/sys ${ROMFS_DIR}/img/sys
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${BOREALIS_RES}/material ${ROMFS_DIR}/material
    COMMAND ${NX_NACPTOOL_EXE} --create Chiharu chiharu ${PROJECT_VERSION} chiharu.nacp
    COMMAND ${NX_ELF2NRO_EXE} chiharu.elf chiharu.nro --nacp=chiharu.nacp --romfsdir=${ROMFS_DIR}
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    VERBATIM
)
