target_sources(moonlight-lib PRIVATE plugin_json.c plugin_hevc.c plugin_input.c plugin_host.c plugin_session.c plugin_stage.c)

find_library(STREAMING_PLUGINS_LIBRARY streaming_plugins PATHS ${ECLIPSE_STREAMING_PLUGINS}/lib
        NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
target_include_directories(moonlight-lib PUBLIC ${ECLIPSE_STREAMING_PLUGINS}/include)
target_link_libraries(moonlight-lib PUBLIC ${STREAMING_PLUGINS_LIBRARY})
