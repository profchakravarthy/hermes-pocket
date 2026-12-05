cmake_minimum_required(VERSION 3.16)

# Include TailTiny ESP-IDF component (includes bundled wireguard_lwip)
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/external/tailtiny/components/tailtiny"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(hermes_pocket)
