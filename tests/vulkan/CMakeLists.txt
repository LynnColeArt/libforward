cmake_minimum_required(VERSION 3.20)
project(scoundrill_vulkan_bootstrap LANGUAGES C CXX)

find_package(Git REQUIRED)
set(GODOT_SOURCE "" CACHE PATH "Scratch checkout of the pinned Godot source")
file(READ "${CMAKE_CURRENT_LIST_DIR}/../../upstream.json" upstream)
string(JSON revision GET "${upstream}" revision)
execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${GODOT_SOURCE}" rev-parse HEAD
    RESULT_VARIABLE git_result
    OUTPUT_VARIABLE source_revision
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT GODOT_SOURCE OR NOT git_result EQUAL 0 OR NOT source_revision STREQUAL revision)
    message(FATAL_ERROR "GODOT_SOURCE must be a checkout at ${revision}")
endif()
execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${GODOT_SOURCE}" diff --quiet HEAD --
    RESULT_VARIABLE git_result
)
if(NOT git_result EQUAL 0)
    message(FATAL_ERROR "GODOT_SOURCE has tracked changes")
endif()

add_executable(vulkan_bootstrap bootstrap.cpp "${GODOT_SOURCE}/thirdparty/volk/volk.c")
target_compile_features(vulkan_bootstrap PRIVATE cxx_std_17)
target_include_directories(vulkan_bootstrap PRIVATE
    "${GODOT_SOURCE}/thirdparty/volk"
    "${GODOT_SOURCE}/thirdparty/vulkan/include"
)
target_link_libraries(vulkan_bootstrap PRIVATE ${CMAKE_DL_LIBS})

enable_testing()
add_test(NAME vulkan_without_surface COMMAND vulkan_bootstrap)
set_tests_properties(vulkan_without_surface PROPERTIES TIMEOUT 30)
