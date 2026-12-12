cmake_minimum_required(VERSION 3.21)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

project(MiniRedis VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(miniredis_logger
    src/utils/logger.cpp
)
target_include_directories(miniredis_logger PUBLIC include)

add_library(miniredis_protocol
    src/protocol/resp_encoder.cpp
    src/protocol/resp_parser.cpp
)
target_include_directories(miniredis_protocol PUBLIC include)

add_library(miniredis_storage
    src/storage/compaction.cpp
    src/storage/compaction_strategy.cpp
    src/storage/immutable_memtable.cpp
    src/storage/memtable.cpp
    src/storage/snapshot.cpp
    src/storage/sstable.cpp
    src/storage/sstable_reader.cpp
    src/storage/storage_engine.cpp
    src/storage/wal.cpp
)
target_include_directories(miniredis_storage PUBLIC include)

add_library(miniredis_database
    src/database/command_executor.cpp
    src/database/database.cpp
    src/database/hash_store.cpp
)
target_include_directories(miniredis_database PUBLIC include)
target_link_libraries(miniredis_database PUBLIC miniredis_protocol miniredis_storage)

add_library(miniredis_server
    src/server/client_handler.cpp
    src/server/config.cpp
    src/server/thread_pool.cpp
    src/server/tcp_server.cpp
)
target_include_directories(miniredis_server PUBLIC include)
target_link_libraries(miniredis_server PUBLIC
    miniredis_database
    miniredis_logger
    miniredis_protocol
    miniredis_storage
    ws2_32
)

add_executable(miniredis
    src/main.cpp
)
target_link_libraries(miniredis PRIVATE miniredis_server)

add_executable(miniredis_benchmark
    tests/benchmark/client_benchmark.cpp
)
target_link_libraries(miniredis_benchmark PRIVATE ws2_32)

if(MSVC)
    target_compile_options(miniredis_logger PRIVATE /W4 /permissive-)
    target_compile_options(miniredis_protocol PRIVATE /W4 /permissive-)
    target_compile_options(miniredis_storage PRIVATE /W4 /permissive-)
    target_compile_options(miniredis_database PRIVATE /W4 /permissive-)
    target_compile_options(miniredis_server PRIVATE /W4 /permissive-)
    target_compile_options(miniredis PRIVATE /W4 /permissive-)
    target_compile_options(miniredis_benchmark PRIVATE /W4 /permissive-)
else()
    target_compile_options(miniredis_logger PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis_protocol PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis_storage PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis_database PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis_server PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
