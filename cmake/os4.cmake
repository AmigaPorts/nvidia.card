# SPDX-License-Identifier: MPL-2.0
add_library(nvidia_gm206 STATIC
    ${GM206_DISPLAY_SOURCES}
    ${GM206_OUTPUT_SOURCES}
    ${GM206_ENGINE_SOURCES}
    ${display_init}
    src/program.c
    src/os4/pci.c
    src/os4/display.c
    src/os4/mode.c
    src/os4/board.c
)
target_include_directories(nvidia_gm206 PUBLIC include/private PRIVATE include)
target_compile_options(nvidia_gm206 PRIVATE -O2 -ffreestanding -fno-builtin -fno-common
    -fno-pic -msdata=none -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror)

target_sources(NvidiaInfo PRIVATE src/os4/probe.c)
target_compile_options(NvidiaInfo PRIVATE -mcrt=newlib -O2 -Wall -Wextra -Werror)
target_link_options(NvidiaInfo PRIVATE -mcrt=newlib)
target_link_libraries(nvidia_gm206 PUBLIC pcie)
target_link_libraries(NvidiaInfo PRIVATE nvidia_gm206)

target_sources(nvidia.card PRIVATE src/os4/resident.c src/os4/memory.c)
target_link_libraries(nvidia.card PRIVATE nvidia_gm206 gcc)
target_compile_options(nvidia.card PRIVATE -O2
    -fno-pic -msdata=none -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror)
target_link_options(nvidia.card PRIVATE -Wl,--emit-relocs,-e,0
    -Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/src/os4/module.lds)
set_target_properties(nvidia.card PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/os4/module.lds)

install(TARGETS nvidia.card RUNTIME DESTINATION Kickstart)
