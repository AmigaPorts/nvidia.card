# SPDX-License-Identifier: MPL-2.0
if(NOT TARGET rtg3d)
    CPMGetPackage(rtg3d.library)
endif()

add_library(nvidia_hardware OBJECT
    src/copy.c
    src/pci.c
    ${GM206_DISPLAY_SOURCES}
    src/g84.c
    src/coldstart.c
    ${display_init}
)

target_include_directories(nvidia_hardware PRIVATE include/private)
target_link_libraries(nvidia_hardware PRIVATE pcie)
target_compile_options(nvidia_hardware PRIVATE -Os -m68040 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)

add_library(nvidia_viewport OBJECT src/viewport.c)
target_link_libraries(nvidia_viewport PRIVATE rtg3d)
target_compile_options(nvidia_viewport PRIVATE -Os -m68040 -m68881 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)

target_sources(nvidia.card PRIVATE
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
)
target_compile_options(nvidia.card PRIVATE -Os -m68040 -fomit-frame-pointer)
set_source_files_properties(src/gm206_card.c src/gm206_3d.c PROPERTIES COMPILE_OPTIONS -O2)
set_property(TARGET nvidia.card APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds")
target_link_options(nvidia.card PRIVATE -m68020 -s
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
install(FILES README.md DESTINATION Nvidia)

add_library(nvidia_program STATIC src/program.c)
target_include_directories(nvidia_program PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_compile_options(nvidia_program PRIVATE -Os -m68020 -ffreestanding -fno-builtin -Wall -Wextra -Werror)
install(TARGETS nvidia_program ARCHIVE DESTINATION lib)
install(FILES include/nvidia/draw.h include/nvidia/program.h include/nvidia/programmable.h DESTINATION include/nvidia)

target_sources(NvidiaInfo PRIVATE src/probe.c)
target_include_directories(NvidiaInfo PRIVATE include/private)
target_compile_options(NvidiaInfo PRIVATE -Os -m68040 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)
set_property(TARGET NvidiaInfo APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/nvidiainfo.lds")
target_link_options(NvidiaInfo PRIVATE -nostdlib -nostartfiles "-Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/nvidiainfo.lds")
target_link_libraries(NvidiaInfo PRIVATE nvidia_hardware nvidia_program pcie gcc)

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
