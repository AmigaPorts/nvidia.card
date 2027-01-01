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

if(NOT TARGET pcie)
    CPMGetPackage(pcie.library)
endif()

if(AMIGAOS4)
    sfdc(sfd/os4/nvidia.sfd)
    target_include_directories(nvidia INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    install(FILES include/nvidia/board.h DESTINATION Developer/include/nvidia)
    install(FILES sfd/os4/nvidia.sfd DESTINATION Developer/sfd)
    install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/include/" DESTINATION Developer/include)
else()
    sfdc(sfd/nvidia_lib.sfd)
endif()

add_executable(nvidia.card)
target_compile_definitions(nvidia.card PRIVATE
    VERSION_STRING="${VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
    LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}"
)

set(display_init
    src/devinit.c
    src/pll.c
    src/post.c
    src/display_mode.c
)
add_executable(NvidiaInfo)
target_compile_definitions(NvidiaInfo PRIVATE VERSION_STRING="${VERSTRING}")
target_link_libraries(nvidia.card PRIVATE nvidia)
target_compile_options(nvidia.card PRIVATE -ffreestanding -fno-common -fno-builtin -Wall -Wextra -Werror)
target_link_options(nvidia.card PRIVATE -nostdlib -nostartfiles)

install(TARGETS NvidiaInfo RUNTIME DESTINATION Nvidia)
install(FILES SOURCES.md LICENSE COPYING.MIT COPYING.NVIDIA COPYING.NOUVEAU DESTINATION Nvidia)

if(AMIGAOS4)
    include(cmake/os4.cmake)
else()
    include(cmake/m68k.cmake)
endif()
