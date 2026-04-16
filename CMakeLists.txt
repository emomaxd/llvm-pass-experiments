cmake_minimum_required(VERSION 3.12)
project(LLVMPassExperiments)

set(CMAKE_CXX_STANDARD 17)

find_package(LLVM REQUIRED CONFIG)

include(AddLLVM)

add_definitions(${LLVM_DEFINITIONS})
include_directories(${LLVM_INCLUDE_DIRS})
link_directories(${LLVM_LIBRARY_DIRS})

add_subdirectory(skeleton)
add_subdirectory(passes/logop)
add_subdirectory(passes/domtree)
add_subdirectory(passes/liveness)
add_subdirectory(passes/dce)
add_subdirectory(passes/cse)
add_subdirectory(passes/loops)
add_subdirectory(passes/copy-prop)
add_subdirectory(passes/wave-divergence)
add_subdirectory(passes/vgpr-pressure)
add_subdirectory(passes/mem-coalesce)
