# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly

# Force Ninja to use response files to completely solve the 32KB Windows command line length limit
if("${CMAKE_GENERATOR}" MATCHES "Ninja")
    set(CMAKE_NINJA_FORCE_RESPONSE_FILE 1 CACHE INTERNAL "")
endif()

cmake_minimum_required(VERSION 3.16)

option(CCACHE_ENABLE "Use ccache to accelerate repeat ESP-IDF builds" ON)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Work around esp-idf-configdep mapping CONFIG_ESP_LVGL_ADAPTER_PARTIAL_AUX_IMG_CACHE
# to a Windows-invalid path containing the reserved device name "aux".
# Only force this off on Windows: elsewhere it makes idf.py's default
# `-DCONFIGDEP_ENABLE=True` permanently disagree with the forced cache value, which
# makes idf.py re-run CMake configure on every build/flash (~24s each time).
if(CMAKE_HOST_WIN32)
    set(CONFIGDEP_ENABLE 0 CACHE BOOL "Disable esp-idf-configdep for Windows AUX path compatibility" FORCE)
endif()

# esp-sr 2.4.4 is the only version pinned by gmf_ai_audio, but on this board's
# ESP32-P4 rev v1.3 chip the rev>=3.0 prebuilt libraries trap on an unsupported
# PIE instruction.  The rev<3.0 ("less_v3") libraries are required, yet esp-sr's
# CMakeLists rejects ESP-IDF 6.x and those archives carry a stale vendor
# relocation number that IDF 6.x binutils misreads.  Patch both before the
# esp-sr component CMakeLists is processed.  On a completely fresh component
# download the first configure may stop in esp-sr; run the configure again and
# this patch is applied first.
set(BROOKESIA_ESP_SR_DIR "${CMAKE_CURRENT_LIST_DIR}/managed_components/espressif__esp-sr")
if(EXISTS "${BROOKESIA_ESP_SR_DIR}/CMakeLists.txt")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        execute_process(
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_LIST_DIR}/tools/patch_esp_sr_less_v3.py"
                    "${BROOKESIA_ESP_SR_DIR}"
            RESULT_VARIABLE _esp_sr_patch_result
            OUTPUT_VARIABLE _esp_sr_patch_output
            ERROR_VARIABLE _esp_sr_patch_output
        )
        if(NOT _esp_sr_patch_result EQUAL 0)
            message(WARNING "esp-sr patch failed: ${_esp_sr_patch_output}")
        endif()
    endif()
endif()

project(system_monitor)

# Temporary workaround for `espressif__mcp-c-sdk` stringop-truncation warning
idf_build_set_property(COMPILE_OPTIONS -Wno-error=stringop-truncation APPEND)

brookesia_system_super_apply_compile_policy()
