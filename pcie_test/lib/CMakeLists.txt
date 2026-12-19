add_library(pcie_lib STATIC
  pcie_lib.cpp
  pcie_util.cpp)

target_include_directories(pcie_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PCIE_INCLUDE_DIR}")

target_compile_features(pcie_lib PUBLIC cxx_std_20)
target_compile_options(pcie_lib PRIVATE -Wall -Wextra)
