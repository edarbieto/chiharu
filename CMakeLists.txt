cmake_minimum_required(VERSION 3.25)

# Switch only for now. borealis' toolchain file pulls in devkitPro's
# Switch.cmake, so it has to run before project().
set(PLATFORM_SWITCH ON CACHE BOOL "" FORCE)
set(BOREALIS_LIBRARY ${CMAKE_CURRENT_SOURCE_DIR}/library/borealis/library)
# deko3d by default: same UI as OpenGL with ~113 MiB less heap and a faster
# start (see CLAUDE.md). Defined before borealis declares it, which keeps
# borealis' own default (OFF) from winning.
option(USE_DEKO3D "Use deko3d instead of OpenGL" ON)
include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)
include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

# Release unless told otherwise: with no build type there would be no
# optimisation at all. Debug builds log to nxlink (see CLAUDE.md).
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Debug or Release" FORCE)
endif ()

project(chiharu VERSION 0.1.1 LANGUAGES C CXX)

# borealis' toolchain file sets CMAKE_<LANG>_FLAGS to bare -I paths, which
# hides devkitPro's cached platform flags (-march, -mtp=soft, -D__SWITCH__,
# ...). Put them back in front for every target.
set(CMAKE_C_FLAGS "$CACHE{CMAKE_C_FLAGS} ${CMAKE_C_FLAGS}")
set(CMAKE_CXX_FLAGS "$CACHE{CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS}")

add_subdirectory(${BOREALIS_LIBRARY})
# Its headers are not ours to fix: keep them out of our warnings.
set_target_properties(borealis PROPERTIES SYSTEM TRUE)

# Core dependencies come from scripts/fetch-deps.sh, not from devkitPro's
# portlibs (its switch-curl is too old). The finds must look outside the
# devkitPro root for them, as the core's own Switch build does.
set(NX_DEPS ${CMAKE_CURRENT_SOURCE_DIR}/deps/nx)
if (NOT EXISTS ${NX_DEPS}/RELEASE)
    message(FATAL_ERROR "Switch dependencies missing: run scripts/fetch-deps.sh")
endif ()
file(GLOB NX_DEPS_PREFIXES LIST_DIRECTORIES true ${NX_DEPS}/*/)
list(APPEND CMAKE_PREFIX_PATH ${NX_DEPS_PREFIXES})
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)

# The core finds Opus with pkg-config. devkitPro's pkg-config wrapper
# only searches portlibs; plain pkg-config, limited to portlibs, also gets
# CMAKE_PREFIX_PATH (the deps above) from CMake.
find_program(HOST_PKG_CONFIG pkg-config REQUIRED NO_CMAKE_FIND_ROOT_PATH)
set(PKG_CONFIG_EXECUTABLE ${HOST_PKG_CONFIG})
set(ENV{PKG_CONFIG_LIBDIR} ${DEVKITPRO}/portlibs/switch/lib/pkgconfig)

set(LIBCHIAKING_CRYPTO_OPENSSL OFF CACHE BOOL "" FORCE)
set(LIBCHIAKING_CRYPTO_BORINGSSL OFF CACHE BOOL "" FORCE)
set(LIBCHIAKING_CRYPTO_LIBNX ON CACHE BOOL "" FORCE)
set(LIBCHIAKING_MINIUPNPC OFF CACHE BOOL "" FORCE)
set(LIBCHIAKING_SYSTEM_SIMDUTF ON CACHE BOOL "" FORCE)
add_subdirectory(library/libchiaki-core EXCLUDE_FROM_ALL)

# engine: no UI. Links the core; the shell only sees engine/engine.hpp.
add_library(chiharu_engine STATIC
    engine/engine.cpp engine/stores.cpp engine/stream.cpp
    engine/input.cpp engine/audio.cpp engine/video_decoder.cpp engine/video_presenter.cpp)
target_include_directories(chiharu_engine PUBLIC engine)
# For curl_global_cleanup (engine.cpp). curl itself comes linked through the
# core; its imported target is only visible inside the core's directory.
target_include_directories(chiharu_engine SYSTEM PRIVATE ${NX_DEPS}/curl/include)
set_target_properties(chiharu_engine PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
target_compile_options(chiharu_engine PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
# ffmpeg from deps/nx, built with the nvtegra hwaccel. Named by path:
# devkitPro's pkg-config only searches the portlibs.
add_library(ffmpeg INTERFACE)
target_include_directories(ffmpeg SYSTEM INTERFACE ${NX_DEPS}/ffmpeg/include)
target_link_libraries(ffmpeg INTERFACE
    ${NX_DEPS}/ffmpeg/lib/libavcodec.a ${NX_DEPS}/ffmpeg/lib/libavutil.a)
target_link_libraries(chiharu_engine PRIVATE
    libchiaking_chiaki_ng libchiaking_crypto_libnx libchiaking_curl libchiaking_media_opus ffmpeg deko3d)

# Tailscale: this device on the user's tailnet. Our own code; it uses the
# deps' mbedtls (X25519, ChaCha20-Poly1305), nghttp2 and json-c, and curl
# (linked through the core).
option(CHIHARU_TAILSCALE "Reach the home network through Tailscale" ON)
if (CHIHARU_TAILSCALE)
    add_library(chiharu_tailscale STATIC
        modules/tailscale/crypto.cpp modules/tailscale/link.cpp modules/tailscale/control.cpp
        modules/tailscale/netmap.cpp modules/tailscale/tailscale.cpp modules/tailscale/wireguard.cpp
        modules/tailscale/derp.cpp modules/tailscale/dataplane.cpp modules/tailscale/disco.cpp)
    target_include_directories(chiharu_tailscale PUBLIC modules/tailscale modules)
    target_include_directories(chiharu_tailscale SYSTEM PRIVATE ${NX_DEPS}/curl/include ${NX_DEPS}/mbedtls/include
        ${NX_DEPS}/nghttp2/include ${NX_DEPS}/json-c/include)
    set_target_properties(chiharu_tailscale PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    target_compile_options(chiharu_tailscale PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_libraries(chiharu_tailscale PRIVATE ${NX_DEPS}/json-c/lib/libjson-c.a
        ${NX_DEPS}/nghttp2/lib/libnghttp2.a ${NX_DEPS}/curl/lib/libcurl.a ${NX_DEPS}/mbedtls/lib/libmbedcrypto.a)
    target_compile_definitions(chiharu_tailscale PRIVATE $<$<CONFIG:Debug>:CHIHARU_TAILSCALE_TRACE>)
    target_link_libraries(chiharu_engine PRIVATE chiharu_tailscale)
    target_compile_definitions(chiharu_engine PRIVATE CHIHARU_TAILSCALE $<$<CONFIG:Debug>:DEBUG>)
    set(CHIHARU_TUNNEL ON)
endif ()

# A tunnel module brings the engine's tunnel network: lwIP (third-party C,
# built apart without our warnings) and the routing NetworkProvider.
if (CHIHARU_TUNNEL)
    set(LWIP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/library/lwip)
    add_library(lwip STATIC
        ${LWIP_DIR}/src/core/init.c ${LWIP_DIR}/src/core/def.c ${LWIP_DIR}/src/core/inet_chksum.c
        ${LWIP_DIR}/src/core/ip.c ${LWIP_DIR}/src/core/mem.c ${LWIP_DIR}/src/core/memp.c
        ${LWIP_DIR}/src/core/netif.c ${LWIP_DIR}/src/core/pbuf.c ${LWIP_DIR}/src/core/tcp.c
        ${LWIP_DIR}/src/core/tcp_in.c ${LWIP_DIR}/src/core/tcp_out.c ${LWIP_DIR}/src/core/timeouts.c
        ${LWIP_DIR}/src/core/udp.c ${LWIP_DIR}/src/core/ipv4/icmp.c ${LWIP_DIR}/src/core/ipv4/ip4.c
        ${LWIP_DIR}/src/core/ipv4/ip4_addr.c ${LWIP_DIR}/src/core/ipv4/ip4_frag.c)
    target_include_directories(lwip SYSTEM PUBLIC ${LWIP_DIR}/src/include engine/lwip)
    target_sources(chiharu_engine PRIVATE engine/tunnel_network.cpp)
    target_include_directories(chiharu_engine PRIVATE modules)
    target_link_libraries(chiharu_engine PRIVATE lwip)
    target_compile_definitions(chiharu_engine PRIVATE CHIHARU_TUNNEL)
endif ()

# QR codes for PSN sign-in. Third-party C: built apart, without our warnings.
add_library(qrcodegen STATIC library/qrcodegen/c/qrcodegen.c)
target_include_directories(qrcodegen SYSTEM PUBLIC library/qrcodegen/c)

add_executable(chiharu
    shell/main.cpp
    shell/account.cpp
    shell/consoles_tab.cpp
    shell/settings_tab.cpp
    shell/stream_view.cpp
    # libnx service init/exit hooks that borealis' Switch platform expects.
    ${BOREALIS_LIBRARY}/lib/platforms/switch/switch_wrapper.c
)
# C++23: engine.hpp uses std::expected.
set_target_properties(chiharu PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
target_compile_options(chiharu PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
target_link_libraries(chiharu PRIVATE borealis chiharu_engine qrcodegen)
# switch_wrapper.c redirects stdout to nxlink only when DEBUG is defined.
target_compile_definitions(chiharu PRIVATE $<$<CONFIG:Debug>:DEBUG>)
target_compile_definitions(chiharu PRIVATE CHIHARU_VERSION="${PROJECT_VERSION}")
target_link_options(chiharu PRIVATE $<$<CONFIG:Debug>:-Wl,--wrap=svcOutputDebugString>)

# romfs is assembled in the build tree: only the borealis assets the library
# itself loads (hints, system icons, material icons). The font comes from the
# system shared font, so it is left out.
set(BOREALIS_RES ${CMAKE_CURRENT_SOURCE_DIR}/library/borealis/resources)
set(ROMFS_DIR ${CMAKE_BINARY_DIR}/romfs)

if (USE_DEKO3D)
    gen_dksh(${ROMFS_DIR}/shaders)
endif ()

# The engine's video shaders, compiled into the romfs.
find_program(UAM_EXE uam HINTS ${DEVKITPRO}/tools/bin REQUIRED)
set(VIDEO_SHADERS)
foreach (shader video_vsh:vert video_fsh:frag)
    string(REPLACE ":" ";" parts ${shader})
    list(GET parts 0 name)
    list(GET parts 1 stage)
    set(output ${ROMFS_DIR}/shaders/${name}.dksh)
    add_custom_command(OUTPUT ${output}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${ROMFS_DIR}/shaders
        COMMAND ${UAM_EXE} -s ${stage} -o ${output} ${CMAKE_CURRENT_SOURCE_DIR}/engine/shaders/${name}.glsl
        DEPENDS engine/shaders/${name}.glsl)
    list(APPEND VIDEO_SHADERS ${output})
endforeach ()

add_custom_target(chiharu.nro ALL DEPENDS chiharu ${VIDEO_SHADERS} assets/icon.jpg
    # Strings: borealis' own English hints, then ours (with hints for the
    # other languages). The Switch reports Latin American Spanish as
    # es-419 and Spain's as es, Canadian French as fr-CA and France's as
    # fr: each pair gets the same strings.
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${ROMFS_DIR}/i18n
    COMMAND ${CMAKE_COMMAND} -E make_directory ${ROMFS_DIR}/i18n/en-US
    COMMAND ${CMAKE_COMMAND} -E copy ${BOREALIS_RES}/i18n/en-US/hints.json ${ROMFS_DIR}/i18n/en-US/hints.json
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/i18n ${ROMFS_DIR}/i18n
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/i18n/es ${ROMFS_DIR}/i18n/es-419
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/i18n/fr ${ROMFS_DIR}/i18n/fr-CA
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${BOREALIS_RES}/img/sys ${ROMFS_DIR}/img/sys
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${BOREALIS_RES}/material ${ROMFS_DIR}/material
    COMMAND ${NX_NACPTOOL_EXE} --create Chiharu edarbieto ${PROJECT_VERSION} chiharu.nacp
    COMMAND ${NX_ELF2NRO_EXE} chiharu.elf chiharu.nro --nacp=chiharu.nacp --icon=${CMAKE_CURRENT_SOURCE_DIR}/assets/icon.jpg
        --romfsdir=${ROMFS_DIR}
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    VERBATIM
)

# Sends the .nro to hbmenu's netloader (press Y on the Switch) and keeps the
# console's stdout on this terminal. NXLINK_ADDR skips the broadcast lookup.
find_program(NXLINK_EXE nxlink HINTS ${DEVKITPRO}/tools/bin REQUIRED)
set(NXLINK_ADDR "" CACHE STRING "Switch IP for nxlink; empty means broadcast")
add_custom_target(run DEPENDS chiharu.nro
    COMMAND ${NXLINK_EXE} -s $<$<BOOL:${NXLINK_ADDR}>:-a> $<$<BOOL:${NXLINK_ADDR}>:${NXLINK_ADDR}> chiharu.nro
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    USES_TERMINAL
    COMMAND_EXPAND_LISTS
    VERBATIM
)
