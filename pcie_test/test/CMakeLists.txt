add_executable(pcie_executor
  pcie_executor.cpp)

target_compile_features(pcie_executor PRIVATE cxx_std_20)
target_compile_options(pcie_executor PRIVATE -Wall -Wextra)
target_link_libraries(pcie_executor PRIVATE pcie_lib cli)

# Place the binary at the top of the CMake build directory.
set_target_properties(pcie_executor PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

