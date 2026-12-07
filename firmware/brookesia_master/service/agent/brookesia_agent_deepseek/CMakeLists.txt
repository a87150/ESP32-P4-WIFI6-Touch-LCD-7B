set(COMPONENT_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(COMPONENT_SRC_DIR ${COMPONENT_DIR}/src)
set(COMPONENT_INCLUDE_DIRS ${COMPONENT_DIR}/include)
set(COMPONENT_PRIVATE_INCLUDE_DIRS ${COMPONENT_SRC_DIR})
set(COMPONENT_PRIV_REQUIRES "esp_http_client" "brookesia_service_manager" "brookesia_service_helper" "brookesia_agent_device_tools" "espressif__esp-sr" "espressif__esp-dsp")
set(COMPONENT_REQUIRES "esp-tls")
set(COMPONENT_SRCS_C "")
set(COMPONENT_SRCS_CPP "")
file(GLOB_RECURSE DEEPSEEK_SRCS_C ${COMPONENT_SRC_DIR}/*.c)
file(GLOB_RECURSE DEEPSEEK_SRCS_CPP ${COMPONENT_SRC_DIR}/*.cpp)
list(APPEND COMPONENT_SRCS_C ${DEEPSEEK_SRCS_C})
list(APPEND COMPONENT_SRCS_CPP ${DEEPSEEK_SRCS_CPP})

#
# Register Component
#
idf_component_register(
    SRCS ${COMPONENT_SRCS_C} ${COMPONENT_SRCS_CPP}
    INCLUDE_DIRS ${COMPONENT_INCLUDE_DIRS}
    PRIV_INCLUDE_DIRS ${COMPONENT_PRIVATE_INCLUDE_DIRS}
    PRIV_REQUIRES ${COMPONENT_PRIV_REQUIRES}
    REQUIRES ${COMPONENT_REQUIRES}
)

#
# Embed the Chinese TTS voice data (2.9 MB). The xiaole "voice set" library
# only ships a template whose data pointer is NULL; the actual syllables live
# in this .dat file and must be passed to esp_tts_voice_set_init().
#
set(DEEPSEEK_TTS_DATA
    "${CMAKE_CURRENT_LIST_DIR}/../../../examples/system_monitor/managed_components/espressif__esp-sr/esp-tts/esp_tts_chinese/esp_tts_voice_data_xiaole.dat"
)
if(EXISTS "${DEEPSEEK_TTS_DATA}")
    target_add_binary_data(${COMPONENT_LIB} "${DEEPSEEK_TTS_DATA}" BINARY)
else()
    message(WARNING "DeepSeek TTS voice data not found: ${DEEPSEEK_TTS_DATA}")
endif()
if(CONFIG_BROOKESIA_AGENT_DEEPSEEK_ENABLE_AUTO_REGISTER)
    set(BROOKESIA_AGENT_DEEPSEEK_PLUGIN_SYMBOL agent_deepseek_symbol)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        BROOKESIA_AGENT_DEEPSEEK_PLUGIN_SYMBOL=${BROOKESIA_AGENT_DEEPSEEK_PLUGIN_SYMBOL}
    )
    target_link_libraries(${COMPONENT_LIB} PRIVATE "-u ${BROOKESIA_AGENT_DEEPSEEK_PLUGIN_SYMBOL}")
endif()

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)

include(package_manager)
cu_pkg_define_version(${CMAKE_CURRENT_LIST_DIR})

idf_component_optional_requires(PRIVATE json)
