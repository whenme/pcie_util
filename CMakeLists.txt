cmake_minimum_required(VERSION 3.16)
project(pcie_executor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Host / build-server: pcie_executor only (out-of-source).
#   mkdir -p ../build && cd ../build
#   cmake ../pcie_util
#   make
# Product: pcie_executor
#
# Target board: build the kernel module with Make (not CMake):
#   make -C pcie_driver
# Product: pcie_driver/pcie_drv.ko

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR
    "Do not build in ${CMAKE_SOURCE_DIR}.\n"
    "Use an external build directory, for example:\n"
    "  mkdir -p ../build && cd ../build\n"
    "  cmake ../pcie_util && make")
endif()

get_filename_component(_pcie_src_parent "${CMAKE_SOURCE_DIR}" DIRECTORY)
get_filename_component(_pcie_bin_parent "${CMAKE_BINARY_DIR}" DIRECTORY)
if(_pcie_bin_parent STREQUAL CMAKE_SOURCE_DIR)
  message(FATAL_ERROR
    "Build directory ${CMAKE_BINARY_DIR} is inside the source tree.\n"
    "Use a sibling directory such as ${_pcie_src_parent}/build")
endif()

set(PCIE_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/include")

add_subdirectory(pcie_test)

message(STATUS "cmake builds pcie_executor only. Compile with: make")
message(STATUS "pcie_executor: ${CMAKE_BINARY_DIR}/pcie_executor")
message(STATUS "Driver: build on the target board with: make -C ${CMAKE_SOURCE_DIR}/pcie_driver")
