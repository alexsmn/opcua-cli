#ifndef TESTS_TEST_SERVER_H_
#define TESTS_TEST_SERVER_H_

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include <open62541pp/open62541pp.hpp>

// A directory that is deleted together with the object.
class ScopedTempDir {
 public:
  ScopedTempDir();
  ~ScopedTempDir();
  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  std::string File(const std::string& name) const {
    return (path_ / name).string();
  }

 private:
  std::filesystem::path path_;
};

void WriteFile(const std::string& path, std::string_view contents);
std::string ReadFile(const std::string& path);

// A self-signed certificate with the given application URI, and its key.
struct TestCertificate {
  opcua::ByteString certificate;
  opcua::ByteString key;
};
TestCertificate MakeCertificate(const std::string& application_uri,
                                opcua::CertificateFormat format);

inline constexpr char kClientUri[] = "urn:opcua-cli.test.client";
inline constexpr char kUser[] = "operator";
inline constexpr char kPassword[] = "test-password";

// An OPC UA server on a free port of 127.0.0.1, running on its own thread for
// the lifetime of the object. It has one Int32 variable, ns=1;s=answer = 42.
class TestServer {
 public:
  enum class Kind {
    // Security policy None; anonymous and user name logins.
    kPlain,
    // The policies with a certificate as well. Trusts only `trusted_client`.
    kSecure,
  };
  explicit TestServer(Kind kind = Kind::kPlain,
                      const opcua::ByteString& trusted_client = {});
  ~TestServer();
  TestServer(const TestServer&) = delete;
  TestServer& operator=(const TestServer&) = delete;

  // Stops answering while keeping its connections, like a server that hangs.
  void Hang();

  const std::string& url() const { return url_; }
  // The server's certificate in DER, empty for kPlain.
  const opcua::ByteString& certificate() const { return certificate_; }

 private:
  opcua::AccessControlDefault access_control_;
  opcua::ByteString certificate_;
  std::string url_;
  std::unique_ptr<opcua::Server> server_;
  std::atomic<bool> stop_ = false;
  std::thread thread_;
};

#endif  // TESTS_TEST_SERVER_H_
