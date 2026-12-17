find_package(Threads REQUIRED)

add_library(cli STATIC
  src/cli_impl.cpp
  src/cli_pcie.cpp)

target_include_directories(cli
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE
    "${PCIE_INCLUDE_DIR}")

target_compile_features(cli PUBLIC cxx_std_20)
target_compile_options(cli PRIVATE -Wall -Wextra)
target_compile_definitions(cli PUBLIC ASIO_STANDALONE)

target_link_libraries(cli
  PUBLIC
    pcie_lib
    Threads::Threads)
