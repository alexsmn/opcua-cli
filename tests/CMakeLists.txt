# The tests start the built program and a server on 127.0.0.1 inside the test
# process. They use POSIX pipes and sockets, so they run on Linux and macOS only.
find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

add_executable(opcua-cli-tests
  certificates_test.cpp
  cli_test.cpp
  subscribe_test.cpp
  test_server.cpp
)
target_compile_definitions(opcua-cli-tests PRIVATE
  OPCUA_CLI_PATH="$<TARGET_FILE:opcua-cli>"
  OPCUA_CLI_VERSION="${PROJECT_VERSION}"
)
target_link_libraries(opcua-cli-tests PRIVATE
  opcua-cli-core
  open62541pp::open62541pp
  OpenSSL::Crypto
  GTest::gtest_main
)
add_dependencies(opcua-cli-tests opcua-cli)
gtest_discover_tests(opcua-cli-tests)
