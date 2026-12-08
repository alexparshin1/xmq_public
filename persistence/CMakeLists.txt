cmake_minimum_required(VERSION 3.20)

# A standalone measurement tool, deliberately outside the broker's build: it answers "how many
# records a second can this storage engine take, in the shape the broker writes them", and it is
# built from this directory only. Nothing here is compiled into xmq_server.
project(xmq_persistence_bench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# The broker pins one exact SPTK release; the tool must measure with the same one, or the numbers
# would describe a different driver stack than the broker uses.
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../cmake")
find_package(SPTK ${SPTK_VERSION_REQUIRED} QUIET)
if (NOT SPTK_FOUND)
    find_package(SPTK 5.6.24 REQUIRED)
endif()

find_package(Threads REQUIRED)

add_executable(persistence_bench
    src/main.cpp
    src/Options.cpp
    src/RedisWriter.cpp
    src/SqlWriter.cpp
)

target_include_directories(persistence_bench PRIVATE ${SPTK_INCLUDE_DIR})
target_link_libraries(persistence_bench PRIVATE ${SPTK_LIBRARIES} Threads::Threads)
