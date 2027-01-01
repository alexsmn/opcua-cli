// Runs the built program against a server on this machine and checks what a
// user or a script sees: stdout, stderr and the exit code.

#include <gtest/gtest.h>

#include <sys/wait.h>

#include <boost/json.hpp>

#include <array>
#include <cstdio>
#include <string>

#include "test_server.h"

namespace {

struct RunResult {
  int exit_code = -1;
  std::string out;
  std::string err;
};

RunResult RunCli(const std::string& arguments) {
  const ScopedTempDir dir;
  const std::string err_file = dir.File("stderr");
  const std::string command = std::string(OPCUA_CLI_PATH) + " " + arguments +
                              " </dev/null 2>" + err_file;
  RunResult result;
  std::FILE* pipe = popen(command.c_str(), "r");
  std::array<char, 4096> buffer;
  while (const std::size_t size =
             std::fread(buffer.data(), 1, buffer.size(), pipe)) {
    result.out.append(buffer.data(), size);
  }
  const int status = pclose(pipe);
  result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  result.err = ReadFile(err_file);
  return result;
}

bool Contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

constexpr char kAnswer[] = " 'ns=1;s=answer'";

TEST(Cli, PrintsItsVersionAndEveryCommand) {
  EXPECT_EQ(RunCli("--version").out, "opcua-cli " OPCUA_CLI_VERSION "\n");
  const std::string help = RunCli("--help").out;
  for (const char* command :
       {"browse", "read", "write", "endpoints", "subscribe", "watch", "events",
        "generate:nodeset", "dump:nodeset"}) {
    EXPECT_TRUE(Contains(help, std::string("  ") + command + " ")) << command;
  }
}

TEST(Cli, ReadPrintsTheValue) {
  const TestServer server;
  const RunResult result = RunCli("read " + server.url() + kAnswer + " --json");
  EXPECT_EQ(result.exit_code, 0) << result.err;
  EXPECT_EQ(boost::json::parse(result.out).at("Value"), 42);
}

TEST(Cli, SubscribeEndsCleanly) {
  const TestServer server;
  const RunResult result =
      RunCli("subscribe " + server.url() + kAnswer + " --duration=1 --json");
  EXPECT_EQ(result.exit_code, 0) << result.err;
  const boost::json::value row = boost::json::parse(result.out).at(0);
  EXPECT_GE(row.at("count").to_number<int>(), 1);
  EXPECT_FALSE(row.at("server_deleted").as_bool());
}

TEST(Cli, DumpNodesetWritesTheNodes) {
  const TestServer server;
  const ScopedTempDir dir;
  const std::string file = dir.File("nodes.xml");
  const RunResult result = RunCli("dump:nodeset " + server.url() +
                                  " --namespace=1 --output=" + file);
  EXPECT_EQ(result.exit_code, 0) << result.err;
  const std::string xml = ReadFile(file);
  EXPECT_TRUE(Contains(
      xml, "<UAVariable NodeId=\"ns=1;s=answer\" BrowseName=\"1:Answer\""))
      << xml;
}

TEST(Cli, DumpNodesetOfAMissingRootIsAnError) {
  const TestServer server;
  const ScopedTempDir dir;
  const std::string file = dir.File("nodes.xml");
  const RunResult result = RunCli("dump:nodeset " + server.url() +
                                  " '--root=ns=1;s=missing' --output=" + file);
  EXPECT_EQ(result.exit_code, 1);
  EXPECT_TRUE(Contains(result.err, "BadNodeIdUnknown")) << result.err;
  EXPECT_FALSE(std::filesystem::exists(file));
}

TEST(Cli, EventsSubscribes) {
  const TestServer server;
  const RunResult result = RunCli("events " + server.url() + " --duration=0.3");
  EXPECT_EQ(result.exit_code, 0);
  EXPECT_TRUE(Contains(result.err, "subscribed to events on i=2253"))
      << result.err;
  EXPECT_EQ(result.out, "");
}

// A security option that would change nothing is an error, not a silent no-op.
// Each case names a part of its message: the plain server would refuse some of
// them anyway, for another reason.
TEST(Cli, SecurityOptionsWithoutEffectAreRefused) {
  const TestServer server;
  const std::string read = "read " + server.url() + kAnswer + " ";
  struct Case {
    const char* options;
    const char* message;
  };
  const Case cases[] = {
      {"--security-policy=Basic256Sha256", "needs a client certificate"},
      {"--security-policy=NoSuchPolicy", "Unsupported security policy"},
      {"--security-policy=Basic256", "Unsupported security policy"},
      {"--security-mode=Sign", "needs a client certificate"},
      {"--security-mode=Sign --security-policy=None", "other than None"},
      {"--security-mode=None --security-policy=Basic256Sha256",
       "needs --security-mode"},
      {"--cert=client.pem", "together"},
      {"--key=client.key", "together"},
      {"--ca=server.pem", "--ca has no effect"},
      {"--security-mode=None --cert=client.pem --key=client.key",
       "--cert and --key have no effect"},
      {"--cert=/no/such/file --key=/no/such/file", "/no/such/file"},
      {"--password=secret", "--password has no effect"},
      // What a script with unset variables passes.
      {"--security-mode=", "Empty value for --security-mode"},
      {"--cert= --key=", "Empty value for --cert"},
      {"--ca=", "Empty value for --ca"},
      {"--securitymode=Sign", "Unknown option: --securitymode"},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.options);
    const RunResult result = RunCli(read + test_case.options);
    EXPECT_EQ(result.exit_code, 1);
    EXPECT_EQ(result.out, "");
    EXPECT_TRUE(Contains(result.err, test_case.message)) << result.err;
  }
}

TEST(Cli, PasswordWithoutCertificateWorksWithAWarning) {
  const TestServer server;
  const std::string read = "read " + server.url() + kAnswer + " -u " + kUser;
  const RunResult good = RunCli(read + " -p " + kPassword);
  EXPECT_EQ(good.exit_code, 0) << good.err;
  EXPECT_TRUE(Contains(good.err, "password is not encrypted"));
  EXPECT_EQ(RunCli(read + " -p wrong").exit_code, 1);
}

// The server here trusts the client's certificate only, and the program is
// given PEM files, the form `openssl req` writes.
class SecureCliTest : public testing::Test {
 protected:
  SecureCliTest()
      : client_(MakeCertificate(kClientUri, opcua::CertificateFormat::PEM)),
        server_(TestServer::Kind::kSecure, client_.certificate) {
    WriteFile(dir_.File("client.pem"),
              static_cast<std::string_view>(client_.certificate));
    WriteFile(dir_.File("client.key"),
              static_cast<std::string_view>(client_.key));
    WriteFile(dir_.File("server.der"),
              static_cast<std::string_view>(server_.certificate()));
  }

  std::string Certificate() const {
    return " --cert=" + dir_.File("client.pem") +
           " --key=" + dir_.File("client.key");
  }
  RunResult Read(const std::string& options) const {
    return RunCli("read " + server_.url() + kAnswer + " --json --debug-stderr" +
                  options);
  }

  const ScopedTempDir dir_;
  const TestCertificate client_;
  const TestServer server_;
};

TEST_F(SecureCliTest, EveryModeAndPolicyConnects) {
  for (const char* mode : {"Sign", "SignAndEncrypt"}) {
    for (const char* policy :
         {"Basic256Sha256", "Aes128_Sha256_RsaOaep", "Aes256_Sha256_RsaPss"}) {
      SCOPED_TRACE(std::string(mode) + " " + policy);
      const RunResult result =
          Read(Certificate() + " --ca=" + dir_.File("server.der") +
               " --security-mode=" + mode + " --security-policy=" + policy);
      ASSERT_EQ(result.exit_code, 0) << result.err;
      EXPECT_EQ(boost::json::parse(result.out).at("Value"), 42);
      // The option chose the channel, rather than merely not preventing one.
      EXPECT_TRUE(Contains(result.err,
                           std::string("selected with SecurityMode ") + mode +
                               ", SecurityPolicy http://opcfoundation.org/UA/"
                               "SecurityPolicy#" +
                               policy))
          << result.err;
      EXPECT_FALSE(Contains(result.err, "ApplicationUri")) << result.err;
    }
  }
}

TEST_F(SecureCliTest, CertificateAloneMeansSignAndEncrypt) {
  const RunResult result = Read(Certificate());
  ASSERT_EQ(result.exit_code, 0) << result.err;
  EXPECT_TRUE(Contains(result.err, "selected with SecurityMode SignAndEncrypt"))
      << result.err;
  EXPECT_TRUE(Contains(result.err, "certificate is not checked"));
}

TEST_F(SecureCliTest, UntrustedServerIsRefused) {
  // A valid certificate, but not this server's.
  const RunResult result =
      Read(Certificate() + " --ca=" + dir_.File("client.pem"));
  EXPECT_EQ(result.exit_code, 1);
  EXPECT_EQ(result.out, "");
}

TEST_F(SecureCliTest, PasswordIsEncryptedWithACertificate) {
  for (const char* mode : {"None", "SignAndEncrypt"}) {
    SCOPED_TRACE(mode);
    const RunResult result = Read(Certificate() + " --security-mode=" + mode +
                                  " -u " + kUser + " -p " + kPassword);
    EXPECT_EQ(result.exit_code, 0) << result.err;
    EXPECT_FALSE(Contains(result.err, "password is not encrypted"));
    // Encrypted or not, the user learns that the recipient is unchecked.
    EXPECT_TRUE(Contains(result.err, "certificate is not checked"));
  }
}

// The library's own remarks while it loads the certificate are not shown, or
// every secured command would start with them.
TEST_F(SecureCliTest, LoadingTheCertificateIsQuiet) {
  const RunResult result =
      RunCli("read " + server_.url() + kAnswer + Certificate() +
             " --ca=" + dir_.File("server.der"));
  EXPECT_EQ(result.exit_code, 0) << result.err;
  EXPECT_FALSE(Contains(result.err, "Could not add SecurityPolicy"))
      << result.err;
}

TEST_F(SecureCliTest, EndpointsNeedsNoCertificate) {
  const RunResult result = RunCli("endpoints " + server_.url());
  EXPECT_EQ(result.exit_code, 0) << result.err;
  EXPECT_TRUE(Contains(result.out, "SecurityPolicy#Basic256Sha256"));
}

}  // namespace
