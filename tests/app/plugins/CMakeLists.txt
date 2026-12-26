add_unit_test(test_plugin_json test_plugin_json.c)
add_unit_test(test_plugin_hevc test_plugin_hevc.c)

# The two halves of a plugin, built as a plugin author would: the SDK's headers and nothing of Eclipse.
foreach (slot host-provider session-provider)
    add_library(test-${slot} MODULE test_provider.c)
    target_include_directories(test-${slot} PRIVATE ${ECLIPSE_STREAMING_PLUGINS}/include)
    target_compile_definitions(test-${slot} PRIVATE SLOT="${slot}" _GNU_SOURCE)
    set_target_properties(test-${slot} PROPERTIES PREFIX lib OUTPUT_NAME core.${slot}.eclipse-test
            C_VISIBILITY_PRESET hidden)
endforeach ()

# 60 pictures of 640x368 H.264 with access unit delimiters, two of them independent. From ffmpeg's test source:
# ffmpeg -f lavfi -i testsrc2=s=640x368:r=60 -frames:v 60 -pix_fmt yuv420p -c:v libx264 -preset veryfast -bf 0 -g 30
#        -crf 32 -x264-params aud=1:repeat-headers=1:scenecut=0 -bsf:v h264_mp4toannexb plugin_stream.h264
add_executable(test_plugin_session test_plugin_session.c)
target_link_libraries(test_plugin_session PRIVATE unity moonlight-lib)
target_compile_definitions(test_plugin_session PRIVATE TEST_PROVIDER_DIR="$<TARGET_FILE_DIR:test-session-provider>")
add_dependencies(test_plugin_session test-host-provider test-session-provider)
add_test(NAME test_plugin_session COMMAND test_plugin_session ${FIXTURES_PATH_PREFIX}plugin_stream.h264)
