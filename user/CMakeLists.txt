cmake_minimum_required(VERSION 3.15)
project(ram_dedupe_prototype LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(dedupe_simulator dedupe_simulator.cpp dedupe_engine.cpp ml_predictor.cpp scan_scheduler.cpp)
add_executable(dedupe_engine_tests test_engine.cpp dedupe_engine.cpp)
add_executable(dedupe_benchmark benchmark.cpp dedupe_engine.cpp)
# Controller and driver harnesses talk to the Windows driver via Win32 APIs.
if (WIN32)
    add_executable(dedupe_controller controller.cpp)
    add_executable(dedupe_driver_benchmark driver_benchmark.cpp)
    add_executable(dedupe_driver_test driver_test.cpp)
endif()

if (MSVC)
    set(DEDUPE_WARNING_OPTIONS /W4 /WX)
else()
    set(DEDUPE_WARNING_OPTIONS -Wall -Wextra -Wpedantic -Werror)
endif()

foreach(target dedupe_simulator dedupe_engine_tests dedupe_benchmark)
    target_compile_options(${target} PRIVATE ${DEDUPE_WARNING_OPTIONS})
endforeach()

if (WIN32)
    foreach(target dedupe_controller dedupe_driver_benchmark dedupe_driver_test)
        target_compile_options(${target} PRIVATE ${DEDUPE_WARNING_OPTIONS})
    endforeach()
endif()
