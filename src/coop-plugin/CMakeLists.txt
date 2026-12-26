# Co-op as a plugin of Nonary's streaming SDK (README.md). Built with the app's plugin support, from the same headers.
if (NOT FEATURE_PLUGINS OR NOT CMAKE_SHARED_MODULE_SUFFIX STREQUAL ".so")
    return()
endif ()

add_library(eclipse-coop-plugin MODULE coop_provider.c coop_shim.c coop_json.c)
target_link_libraries(eclipse-coop-plugin PRIVATE moonlight-lib)
# One library serves both contracts; the session binding names it as its library (session-provider.json).
set_target_properties(eclipse-coop-plugin PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden
        OUTPUT_NAME "core.host-provider.eclipse-coop")
# PRIVATE COPIES. The application links the same sources, with its own statics; a shared symbol would join the two. Only
# the SDK's entry point is exported, and --no-undefined proves nothing is left to be found in the application.
# --as-needed comes first: it only affects the libraries after it.
target_link_options(eclipse-coop-plugin PRIVATE "LINKER:--as-needed"
        "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map" "LINKER:-Bsymbolic" "LINKER:--gc-sections"
        "LINKER:--no-undefined")
set_property(TARGET eclipse-coop-plugin APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")

if (NOT TARGET_ANDROID)
    add_executable(eclipse-coop-probe EXCLUDE_FROM_ALL probe.c)
    target_include_directories(eclipse-coop-probe PRIVATE "${ECLIPSE_STREAMING_PLUGINS}/include")
    target_link_libraries(eclipse-coop-probe PRIVATE "${ECLIPSE_STREAMING_PLUGINS}/lib/libstreaming_plugins.so")
endif ()

if (TARGET_WEBOS)
    # path_plugins(): $HOME/plugins, and $HOME is the installed package.
    set_target_properties(eclipse-coop-plugin PROPERTIES INSTALL_RPATH "$ORIGIN/../lib/backports:$ORIGIN/../lib")
    install(TARGETS eclipse-coop-plugin LIBRARY DESTINATION plugins)
    install(FILES bindings/host-provider.json bindings/session-provider.json DESTINATION plugins)
    install(FILES "${ECLIPSE_STREAMING_PLUGINS}/lib/libstreaming_plugins.so" DESTINATION lib/backports)
    add_dependencies(moonlight eclipse-coop-plugin)
endif ()
