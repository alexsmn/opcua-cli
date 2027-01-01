#include "test_server.h"

#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

namespace {

constexpr char kServerUri[] = "urn:open62541.server.application";

// A port nobody listens on right now. Another process could take it before the
// server does; the server then fails to start and the test says so.
std::uint16_t FindFreePort() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  const bool ok =
      fd >= 0 &&
      bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
      getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0;
  close(fd);
  if (!ok) {
    throw std::runtime_error("No free port");
  }
  return ntohs(address.sin_port);
}

}  // namespace

ScopedTempDir::ScopedTempDir() {
  std::string name =
      (std::filesystem::temp_directory_path() / "opcua-cli-XXXXXX").string();
  if (mkdtemp(name.data()) == nullptr) {
    throw std::runtime_error("Cannot create a temporary directory");
  }
  path_ = name;
}

ScopedTempDir::~ScopedTempDir() {
  std::error_code ignored;
  std::filesystem::remove_all(path_, ignored);
}

void WriteFile(const std::string& path, std::string_view contents) {
  std::ofstream(path, std::ios::binary) << contents;
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

TestCertificate MakeCertificate(const std::string& application_uri,
                                opcua::CertificateFormat format) {
  const std::vector<opcua::String> subject{opcua::String("O=opcua-cli"),
                                           opcua::String("CN=test")};
  const std::vector<opcua::String> names{
      opcua::String("DNS:localhost"), opcua::String("URI:" + application_uri)};
  auto created = opcua::createCertificate(subject, names, format);
  return {std::move(created.certificate), std::move(created.privateKey)};
}

TestServer::TestServer(Kind kind, const opcua::ByteString& trusted_client)
    : access_control_(true,
                      std::vector<opcua::Login>{
                          {opcua::String(kUser), opcua::String(kPassword)}}) {
  const std::uint16_t port = FindFreePort();
  url_ = "opc.tcp://127.0.0.1:" + std::to_string(port);

  opcua::ServerConfig config;
  if (kind == Kind::kSecure) {
    TestCertificate own =
        MakeCertificate(kServerUri, opcua::CertificateFormat::DER);
    certificate_ = own.certificate;
    const std::vector<opcua::ByteString> trusted{trusted_client};
    config = opcua::ServerConfig(port, own.certificate, own.key, trusted, {});
  } else {
    config = opcua::ServerConfig(port);
    config->allowNonePolicyPassword = true;
  }
  config.setLogger([](auto, auto, auto) {});
  config.setAccessControl(access_control_);
  server_ = std::make_unique<opcua::Server>(std::move(config));

  opcua::Node(*server_, opcua::ObjectId::ObjectsFolder)
      .addVariable({1, "answer"}, "Answer")
      .writeDataType<std::int32_t>()
      .writeValue(opcua::Variant(std::int32_t{42}));

  // Starts listening here, so that a client may connect once this returns.
  server_->runIterate();
  thread_ = std::thread([this] {
    while (!stop_) {
      server_->runIterate();
    }
  });
}

TestServer::~TestServer() {
  Hang();
}

void TestServer::Hang() {
  stop_ = true;
  if (thread_.joinable()) {
    thread_.join();
  }
}
