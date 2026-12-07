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

add_executable(miniredis
    src/main.cpp
)
target_link_libraries(miniredis PRIVATE miniredis_logger)

if(MSVC)
    target_compile_options(miniredis_logger PRIVATE /W4 /permissive-)
    target_compile_options(miniredis PRIVATE /W4 /permissive-)
else()
    target_compile_options(miniredis_logger PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(miniredis PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
