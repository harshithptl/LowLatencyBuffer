cmake_minimum_required(VERSION 3.25)
project(LowLatencyBuffer 
        VERSION 0.1.0 
        DESCRIPTION "High-performance SPSC buffer for exchange infrastructure"
        LANGUAGES CXX)

# --- 1. Compiler Settings (C++26 Ready) ---
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# M4 Specific Performance Flags
if(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
    set(ARCH_FLAGS "-mcpu=apple-m4")
else()
    set(ARCH_FLAGS "-march=native")
endif()

# --- 2. Define the Library Target ---
# Since your buffer is header-only (template), INTERFACE is correct.
add_library(llb_core INTERFACE)

# This tells anyone linking to llb_core where to find the headers
target_include_directories(llb_core INTERFACE 
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# --- 3. Compile Options (Strict for Quants) ---
target_compile_options(llb_core INTERFACE
    $<$<CONFIG:Release>:-O3 ${ARCH_FLAGS} -ffast-math -flto>
    $<$<CONFIG:Debug>:-g -O0 -Wall -Wextra -Wpedantic -Wshadow>
)

# --- 4. Threading Support ---
# Crucial for SPSC: find and link the system threading library
find_package(Threads REQUIRED)

# --- 5. Executables ---
# We create the benchmark app and link it to our core library
add_executable(LowLatencyBuffer main.cpp src/slab_allocator.cpp src/order_book.cpp)

# Linking llb_core gives main.cpp access to the include/ folder and the O3 flags
target_link_libraries(LowLatencyBuffer PRIVATE llb_core Threads::Threads)

set(LLB_ENGINE_SOURCES src/slab_allocator.cpp src/order_book.cpp)

# --- 6. Benchmarks ---
# ring_bench: the SPSC ring alone (latency, paced latency, throughput).
add_executable(ring_bench bench/ring_bench.cpp)
target_link_libraries(ring_bench PRIVATE llb_core Threads::Threads)

# book_bench: the order book alone, single-threaded.
add_executable(book_bench bench/book_bench.cpp ${LLB_ENGINE_SOURCES})
target_link_libraries(book_bench PRIVATE llb_core)

# --- 7. Tests ---
enable_testing()
add_executable(order_book_test tests/order_book_test.cpp ${LLB_ENGINE_SOURCES})
target_link_libraries(order_book_test PRIVATE llb_core)
add_test(NAME order_book_test COMMAND order_book_test)