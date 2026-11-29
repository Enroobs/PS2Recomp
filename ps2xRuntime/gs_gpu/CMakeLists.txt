# ps2x_gs_gpu.dll: optional Vulkan GS backend (parallel-gs) loaded by the runtime when PS2X_GS_BACKEND=gpu.
# Built separately from the main project so ps2EntryRunner gains no link dependencies:
#   cmake -S <this dir> -B <build dir> -G "Visual Studio 18 2026" -A x64 -DPARALLEL_GS_DIR=<parallel-gs checkout>
#   cmake --build <build dir> --config Release --target ps2x_gs_gpu
# parallel-gs is LGPL-3.0+ (Granite MIT); see its COPYING.LGPLv3.
cmake_minimum_required(VERSION 3.18)
if (POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
# The runtime is built /MD; the DLL and parallel-gs must use the same CRT (STL objects cross the boundary).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
project(ps2x_gs_gpu LANGUAGES CXX C)

set(PARALLEL_GS_DIR "" CACHE PATH "parallel-gs checkout (with Granite, volk and Vulkan-Headers submodules)")
if (NOT EXISTS "${PARALLEL_GS_DIR}/gs/gs_interface.hpp")
    message(FATAL_ERROR "Set PARALLEL_GS_DIR to a parallel-gs checkout")
endif()
set(PARALLEL_GS_STANDALONE ON CACHE BOOL "" FORCE)
add_subdirectory("${PARALLEL_GS_DIR}" parallel-gs EXCLUDE_FROM_ALL)

# parallel-gs compiles with /MP (all cores). Keep the machine's load low: at most 2 compiler processes.
get_target_property(_pgs_opts parallel-gs COMPILE_OPTIONS)
if (_pgs_opts)
    list(TRANSFORM _pgs_opts REPLACE "^/MP$" "/MP2")
    set_target_properties(parallel-gs PROPERTIES COMPILE_OPTIONS "${_pgs_opts}")
endif()

set(PS2X_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
add_library(ps2x_gs_gpu SHARED "${PS2X_RUNTIME_DIR}/src/lib/gs/gs_gpu_backend.cpp")
target_include_directories(ps2x_gs_gpu PRIVATE "${PS2X_RUNTIME_DIR}/include")
target_link_libraries(ps2x_gs_gpu PRIVATE parallel-gs)
target_compile_definitions(ps2x_gs_gpu PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(ps2x_gs_gpu PRIVATE /EHsc /MP2 /Zi)
target_link_options(ps2x_gs_gpu PRIVATE /DEBUG /OPT:REF /OPT:ICF)
set_target_properties(ps2x_gs_gpu PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)

# Self-test: the same GS work through GSCpuBackend and the GPU backend, local memory compared byte for byte.
add_executable(gs_gpu_selftest
    gs_gpu_selftest.cpp
    "${PS2X_RUNTIME_DIR}/src/lib/gs/gs_cpu_backend.cpp"
    "${PS2X_RUNTIME_DIR}/src/lib/gs/ps2_gs_memory.cpp")
target_include_directories(gs_gpu_selftest PRIVATE "${PS2X_RUNTIME_DIR}/include")
target_link_libraries(gs_gpu_selftest PRIVATE ps2x_gs_gpu)
target_compile_definitions(gs_gpu_selftest PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(gs_gpu_selftest PRIVATE /EHsc /MP2)
set_target_properties(gs_gpu_selftest PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
