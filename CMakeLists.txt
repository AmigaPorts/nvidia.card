# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.14.0)
project(nvidia.card LANGUAGES C VERSION 1.35)

set(CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

include(CPM-init)
get_verstring(VERSTRING)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/install" CACHE PATH "Install path" FORCE)
endif()

set(GM206_DISPLAY_SOURCES
    src/gm206.c
    src/gm206_rom.c
    src/gm206_vram.c
    src/gm206_firmware.c
    src/gm206_post.c
    src/gm206_hdmi.c
    src/gm206_dp.c
)

set(GM206_OUTPUT_SOURCES
    src/gm206_clock.c
    src/gm206_channel.c
    src/gm206_output.c
    src/gm206_audio.c
    src/hdmi_edid.c
)

set(GM206_ENGINE_SOURCES
    src/gm206_2d.c
    src/gm206_vm.c
    src/gm206_fifo.c
    src/gm206_ce.c
    src/gm206_gr_firmware.c
    src/gm206_acr.c
    src/gm206_gr.c
    src/gm206_3d.c
    src/gm206_program_layout.c
    src/gm206_texture.c
    src/gm206_grctx.c
)

if(AMIGAOS4)
    add_library(nvidia_gm206 STATIC
        ${GM206_DISPLAY_SOURCES}
        ${GM206_OUTPUT_SOURCES}
        ${GM206_ENGINE_SOURCES}
        src/devinit.c
        src/pll.c
        src/post.c
        src/display_mode.c
        src/program.c
        src/os4/pci.c
        src/os4/display.c
        src/os4/mode.c
        src/os4/board.c
    )
    target_include_directories(nvidia_gm206 PUBLIC include/private PRIVATE include)
    target_compile_options(nvidia_gm206 PRIVATE -O2 -ffreestanding -fno-builtin -fno-common
        -fno-pic -msdata=none -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror)

    add_executable(NvidiaInfo src/os4/probe.c)
    target_compile_definitions(NvidiaInfo PRIVATE VERSION_STRING="${VERSTRING}")
    target_compile_options(NvidiaInfo PRIVATE -mcrt=newlib -O2 -Wall -Wextra -Werror)
    target_link_options(NvidiaInfo PRIVATE -mcrt=newlib)
    if(TARGET pcie)
        target_link_libraries(nvidia_gm206 PUBLIC pcie)
    else()
        CPMGetPackage(PcieOs4SDK)
        target_include_directories(nvidia_gm206 PUBLIC "${PcieOs4SDK_SOURCE_DIR}/include")
    endif()
    target_link_libraries(NvidiaInfo PRIVATE nvidia_gm206)

    add_executable(nvidia.card src/os4/resident.c src/os4/memory.c)
    target_link_libraries(nvidia.card PRIVATE nvidia_gm206 gcc)
    target_compile_definitions(nvidia.card PRIVATE
        VERSION_STRING="${VERSTRING}"
        LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
        LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
        LIBRARY_NAME="${PROJECT_NAME}")
    target_compile_options(nvidia.card PRIVATE -O2 -ffreestanding -fno-common -fno-builtin
        -fno-pic -msdata=none -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror)
    target_link_options(nvidia.card PRIVATE -nostdlib -nostartfiles -Wl,--emit-relocs,-e,0
        -Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/src/os4/module.lds)
    set_target_properties(nvidia.card PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/os4/module.lds)

    install(TARGETS nvidia.card RUNTIME DESTINATION Kickstart)
    install(TARGETS NvidiaInfo RUNTIME DESTINATION Nvidia)
    install(FILES SOURCES.md LICENSE COPYING.MIT COPYING.NVIDIA COPYING.NOUVEAU DESTINATION Nvidia)
    return()
endif()

if(NOT TARGET pcie)
    CPMGetPackage(pcie.library)
endif()

if(NOT TARGET rtg3d)
    CPMGetPackage(rtg3d.library)
endif()

add_library(nvidia_hardware OBJECT
    src/copy.c
    src/pci.c
    ${GM206_DISPLAY_SOURCES}
    src/g84.c
    src/coldstart.c
    src/devinit.c
    src/pll.c
    src/post.c
    src/display_mode.c
)

target_include_directories(nvidia_hardware PRIVATE include/private)
target_link_libraries(nvidia_hardware PRIVATE pcie)
target_compile_options(nvidia_hardware PRIVATE -Os -m68040 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)

add_library(nvidia_viewport OBJECT src/viewport.c)
target_link_libraries(nvidia_viewport PRIVATE rtg3d)
target_compile_options(nvidia_viewport PRIVATE -Os -m68040 -m68881 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)

add_executable(nvidia.card
    src/main.c
    src/scanout.c
    src/gm206_card.c
    ${GM206_OUTPUT_SOURCES}
    src/blitter.c
    ${GM206_ENGINE_SOURCES}
    src/render.c
    src/nouveau/context.c
)

target_include_directories(nvidia.card PRIVATE include include/private)
target_compile_definitions(nvidia.card PRIVATE
    RTG3D_COMPILER_WORKER
    RTG3D_RESOURCE_CACHE
    VERSION_STRING="${VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
    LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}"
)
target_compile_options(nvidia.card PRIVATE -Os -m68040 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)
set_source_files_properties(src/gm206_card.c src/gm206_3d.c PROPERTIES COMPILE_OPTIONS -O2)
set_property(TARGET nvidia.card APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds")
target_link_options(nvidia.card PRIVATE -m68020 -nostdlib -nostartfiles -s
    "-Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds"
    "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/nvidia.card.map")
target_link_libraries(nvidia.card PRIVATE nvidia_hardware nvidia_viewport nvidia_program pcie rtg3d gcc)

check_rom(nvidia.card nvidia.card)
bin_to_header(nvidia.card)

add_project_info(
    "nvidia.card for AmigaOS 3.x"
    "marlon@amigadev.com (Marlon Beijer)"
    "driver/video"
    "m68k-amigaos"
)
add_aminet_readme_generator(nvidia.card "nvidia.card.readme")

install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/nvidia.card DESTINATION Libs/Picasso96)
install(FILES README.md SOURCES.md LICENSE COPYING.MIT COPYING.NVIDIA COPYING.NOUVEAU DESTINATION Nvidia)

add_library(nvidia_program STATIC src/program.c)
target_include_directories(nvidia_program PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_compile_options(nvidia_program PRIVATE -Os -m68020 -ffreestanding -fno-builtin -Wall -Wextra -Werror)
install(TARGETS nvidia_program ARCHIVE DESTINATION lib)
install(FILES include/nvidia/draw.h include/nvidia/program.h include/nvidia/programmable.h DESTINATION include/nvidia)

add_executable(NvidiaInfo src/probe.c)
target_include_directories(NvidiaInfo PRIVATE include/private)
target_compile_definitions(NvidiaInfo PRIVATE VERSION_STRING="${VERSTRING}")
target_compile_options(NvidiaInfo PRIVATE -Os -m68040 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)
set_property(TARGET NvidiaInfo APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/nvidiainfo.lds")
target_link_options(NvidiaInfo PRIVATE -nostdlib -nostartfiles "-Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/nvidiainfo.lds")
target_link_libraries(NvidiaInfo PRIVATE nvidia_hardware nvidia_program pcie gcc)
install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/NvidiaInfo DESTINATION Nvidia/)

sfdc(sfd/nvidia_lib.sfd)
string(REPLACE "${PROJECT_NAME}" "NvidiaControl" CONTROL_VERSION "${VERSTRING}")
add_executable(NvidiaControl src/control.c src/pci.c src/gm206_gr_firmware.c)
target_include_directories(NvidiaControl PRIVATE include/private include)
target_compile_definitions(NvidiaControl PRIVATE VERSION_STRING="${CONTROL_VERSION}")
target_compile_options(NvidiaControl PRIVATE -mcrt=nix20 -m68020 -Os -Wall -Wextra -Werror)
target_link_options(NvidiaControl PRIVATE -mcrt=nix20 -m68020 -s)
target_link_libraries(NvidiaControl PRIVATE nvidia pcie rtg3d)
install(TARGETS NvidiaControl RUNTIME DESTINATION Nvidia)

string(REPLACE "${PROJECT_NAME}" "NvidiaSetup" SETUP_VERSION "${VERSTRING}")
add_executable(NvidiaSetup src/setup.c)
target_compile_definitions(NvidiaSetup PRIVATE VERSION_STRING="${SETUP_VERSION}")
target_compile_options(NvidiaSetup PRIVATE -Os -m68020 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)
set_property(TARGET NvidiaSetup APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/nvidiainfo.lds")
target_link_options(NvidiaSetup PRIVATE -nostdlib -nostartfiles "-Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/nvidiainfo.lds")
target_link_libraries(NvidiaSetup PRIVATE gcc)

add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/NvidiaSetup.info"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup-icon.py" "${CMAKE_CURRENT_BINARY_DIR}/NvidiaSetup.info"
    DEPENDS scripts/setup-icon.py VERBATIM)
add_custom_target(NvidiaSetupIcon ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/NvidiaSetup.info")
install(TARGETS NvidiaSetup RUNTIME DESTINATION .)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/NvidiaSetup.info" DESTINATION .)

configure_file(scripts/Download-GTX960.cmd Download-GTX960.cmd @ONLY NEWLINE_STYLE CRLF)
install(FILES scripts/prepare-gm206.py scripts/Get-GM206.py "${CMAKE_CURRENT_BINARY_DIR}/Download-GTX960.cmd"
    DESTINATION Nvidia)
