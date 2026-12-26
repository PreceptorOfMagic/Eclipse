add_unit_test(test_coop_json test_coop_json.c)
target_sources(test_coop_json PRIVATE ${CMAKE_SOURCE_DIR}/src/coop-plugin/coop_json.c)
target_include_directories(test_coop_json PRIVATE ${CMAKE_SOURCE_DIR}/src/coop-plugin)
