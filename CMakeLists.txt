cmake_minimum_required(VERSION 3.28)

option(OPCUA_CLI_BUILD_TESTS "Build the test suite" OFF)
if(OPCUA_CLI_BUILD_TESTS)
  # Read by the vcpkg toolchain inside project(), so it has to be set before it.
  list(APPEND VCPKG_MANIFEST_FEATURES tests)
endif()

# The one place the version is written; the program gets it from here.
project(opcua_cli_cpp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(open62541pp CONFIG REQUIRED)
find_package(Boost CONFIG REQUIRED COMPONENTS json)
find_package(OpenSSL REQUIRED)

# Everything but main(), so that the tests can link it.
add_library(opcua-cli-core STATIC
  src/certificates.cpp
  src/nodeset.cpp
  src/opcua_client.cpp
  src/span_context.cpp
)
target_include_directories(opcua-cli-core PUBLIC src)
target_compile_features(opcua-cli-core PUBLIC cxx_std_23)
target_link_libraries(opcua-cli-core
  PUBLIC Boost::json
  PRIVATE open62541pp::open62541pp OpenSSL::Crypto
)

add_executable(opcua-cli src/cli.cpp)
target_compile_definitions(opcua-cli PRIVATE
  OPCUA_CLI_VERSION="${PROJECT_VERSION}"
)
target_link_libraries(opcua-cli PRIVATE opcua-cli-core)

install(TARGETS opcua-cli RUNTIME DESTINATION bin)

if(OPCUA_CLI_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
