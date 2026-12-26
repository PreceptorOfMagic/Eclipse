add_unit_test(test_coop_json test_coop_json.c)
target_sources(test_coop_json PRIVATE ${CMAKE_SOURCE_DIR}/src/coop-plugin/coop_json.c)
target_include_directories(test_coop_json PRIVATE ${CMAKE_SOURCE_DIR}/src/coop-plugin)

# The joined picture against each stream decoded alone, by the command-line FFmpeg and its x265.
find_program(FFMPEG_PROGRAM ffmpeg)
find_package(Python3 COMPONENTS Interpreter QUIET)
if (FFMPEG_PROGRAM AND Python3_FOUND)
    add_executable(coop_join_cli ${CMAKE_SOURCE_DIR}/tests/coop/coop_join_cli.c
            ${CMAKE_SOURCE_DIR}/src/app/stream/video/coop_join.c)
    target_include_directories(coop_join_cli PRIVATE ${CMAKE_SOURCE_DIR}/src/app)
    add_test(NAME test_coop_join COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/coop/run_coop_join.py
            $<TARGET_FILE:coop_join_cli>)
    set_tests_properties(test_coop_join PROPERTIES SKIP_RETURN_CODE 77)
endif ()
