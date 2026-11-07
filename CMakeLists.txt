cmake_minimum_required(VERSION 3.16)
project(lock_free_order_matching_engine CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(ENABLE_ASAN "Build with Address/UndefinedBehavior sanitizers" OFF)
option(BUILD_RACE_DEMO "Build the naive-seqlock race demonstration binary" OFF)

add_library(lfmatch INTERFACE)
target_include_directories(lfmatch INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(MSVC)
  target_compile_options(lfmatch INTERFACE /O2 /W4 /EHsc)
else()
  target_compile_options(lfmatch INTERFACE -O2 -Wall -Wextra -Wpedantic)
endif()

# Sanitizers must reach both compile and link steps, and -O1 -g keeps the
# reports readable without making the runs unusably slow.
if(ENABLE_TSAN)
  add_compile_options(-fsanitize=thread -g -O1 -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()
if(ENABLE_ASAN)
  add_compile_options(-fsanitize=address,undefined -g -O1 -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)

add_executable(structures_test tests/structures_test.cpp)
target_link_libraries(structures_test PRIVATE lfmatch Threads::Threads)
target_include_directories(structures_test PRIVATE tests)

add_executable(matching_test tests/matching_test.cpp)
target_link_libraries(matching_test PRIVATE lfmatch Threads::Threads)
target_include_directories(matching_test PRIVATE tests)

add_executable(concurrent_test tests/concurrent_test.cpp)
target_link_libraries(concurrent_test PRIVATE lfmatch Threads::Threads)
target_include_directories(concurrent_test PRIVATE tests)

add_executable(matching_bench src/matching_bench.cpp)
target_link_libraries(matching_bench PRIVATE lfmatch Threads::Threads)

add_executable(queue_fill_model_test tests/queue_fill_model_test.cpp)
target_link_libraries(queue_fill_model_test PRIVATE lfmatch Threads::Threads)
target_include_directories(queue_fill_model_test PRIVATE tests)

add_executable(run_fill_calibration src/run_fill_calibration.cpp)
target_link_libraries(run_fill_calibration PRIVATE lfmatch Threads::Threads)

add_executable(session_protocol_test tests/session_protocol_test.cpp)
target_link_libraries(session_protocol_test PRIVATE lfmatch Threads::Threads)
target_include_directories(session_protocol_test PRIVATE tests)

add_executable(exchange_sim_bench src/exchange_sim_bench.cpp)
target_link_libraries(exchange_sim_bench PRIVATE lfmatch Threads::Threads)

if(BUILD_RACE_DEMO)
  add_executable(seqlock_race_demo src/seqlock_race_demo.cpp)
  target_link_libraries(seqlock_race_demo PRIVATE lfmatch Threads::Threads)
endif()

enable_testing()
add_test(NAME structures COMMAND structures_test)
add_test(NAME matching COMMAND matching_test)
add_test(NAME concurrent COMMAND concurrent_test)
add_test(NAME queue_fill_model COMMAND queue_fill_model_test)
add_test(NAME session_protocol COMMAND session_protocol_test)
