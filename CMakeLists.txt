# Tanzhen (探针) — ESP-IDF project. Build one board with:
#   idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/<vendor>/<board>/sdkconfig.defaults" build
cmake_minimum_required(VERSION 3.16)

# EspHub SDK (eh_agent): $EH_SDK_DIR > -DEH_AGENT_DIR > tag from sdk.version (fetched into the build dir).
if(DEFINED ENV{EH_SDK_DIR} AND NOT "$ENV{EH_SDK_DIR}" STREQUAL "")
    get_filename_component(EH_AGENT_DIR "$ENV{EH_SDK_DIR}" ABSOLUTE)
elseif(NOT DEFINED EH_AGENT_DIR OR "${EH_AGENT_DIR}" STREQUAL "")
    if(NOT DEFINED EH_SDK_TAG OR "${EH_SDK_TAG}" STREQUAL "")
        file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/sdk.version" EH_SDK_TAG LIMIT_COUNT 1)
    endif()
    set(EH_AGENT_DIR "${CMAKE_BINARY_DIR}/eh_agent")
    if(NOT EXISTS "${EH_AGENT_DIR}/CMakeLists.txt")
        include(FetchContent)
        FetchContent_Populate(eh_agent
            GIT_REPOSITORY https://github.com/esphub-ai/esphub-sdk.git
            GIT_TAG "${EH_SDK_TAG}"
            SOURCE_DIR "${EH_AGENT_DIR}")
    endif()
endif()
get_filename_component(_eh_agent_dir_name "${EH_AGENT_DIR}" NAME)
if(NOT "${_eh_agent_dir_name}" STREQUAL "eh_agent")
    message(FATAL_ERROR "EH_AGENT_DIR must point to a directory named 'eh_agent' (got '${EH_AGENT_DIR}').")
endif()

set(EXTRA_COMPONENT_DIRS "${EH_AGENT_DIR}")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tanzhen)
