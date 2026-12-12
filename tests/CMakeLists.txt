include(FetchContent)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
)
FetchContent_MakeAvailable(googletest)

add_executable(miniredis_tests
    unit/compaction_tests.cpp
    unit/command_executor_tests.cpp
    unit/database_tests.cpp
    unit/project_tests.cpp
    unit/resp_tests.cpp
    unit/snapshot_tests.cpp
    unit/storage_engine_tests.cpp
    unit/thread_pool_tests.cpp
    unit/tcp_server_tests.cpp
    unit/wal_tests.cpp
    unit/persistence_tests.cpp
)
target_link_libraries(miniredis_tests PRIVATE miniredis_server GTest::gtest_main)

if(MSVC)
    target_compile_options(miniredis_tests PRIVATE /W4 /permissive-)
else()
    target_compile_options(miniredis_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(GoogleTest)
gtest_discover_tests(miniredis_tests
    PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
