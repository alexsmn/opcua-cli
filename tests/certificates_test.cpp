#include "certificates.h"

#include <gtest/gtest.h>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <functional>

#include "test_server.h"

namespace {

std::string Text(const opcua::ByteString& bytes) {
  return std::string(static_cast<std::string_view>(bytes));
}

std::string ErrorOf(const std::function<void()>& action) {
  try {
    action();
  } catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

std::string Encrypt(const std::string& pem_key) {
  BIO* in = BIO_new_mem_buf(pem_key.data(), static_cast<int>(pem_key.size()));
  EVP_PKEY* key = PEM_read_bio_PrivateKey(in, nullptr, nullptr, nullptr);
  BIO* out = BIO_new(BIO_s_mem());
  std::string passphrase = "secret";
  PEM_write_bio_PKCS8PrivateKey(out, key, EVP_aes_256_cbc(), passphrase.data(),
                                static_cast<int>(passphrase.size()), nullptr,
                                nullptr);
  char* data = nullptr;
  const long size = BIO_get_mem_data(out, &data);
  std::string result(data, static_cast<std::size_t>(size));
  BIO_free(out);
  EVP_PKEY_free(key);
  BIO_free(in);
  return result;
}

class CertificatesTest : public testing::Test {
 protected:
  CertificatesTest()
      : pem_(MakeCertificate(kClientUri, opcua::CertificateFormat::PEM)) {
    WriteFile(cert_, Text(pem_.certificate));
    WriteFile(key_, Text(pem_.key));
  }

  const ScopedTempDir dir_;
  const TestCertificate pem_;
  const std::string cert_ = dir_.File("cert.pem");
  const std::string key_ = dir_.File("key.pem");
};

TEST_F(CertificatesTest, PemAndDerGiveTheSameCertificate) {
  const ClientCertificate from_pem = LoadClientCertificate(cert_, key_);
  EXPECT_EQ(from_pem.application_uri, kClientUri);

  const std::string der = dir_.File("cert.der");
  WriteFile(der, from_pem.certificate_der);
  EXPECT_EQ(LoadClientCertificate(der, key_).certificate_der,
            from_pem.certificate_der);
}

TEST_F(CertificatesTest, KeyOfAnotherCertificateIsRefused) {
  const TestCertificate other =
      MakeCertificate(kClientUri, opcua::CertificateFormat::PEM);
  WriteFile(key_, Text(other.key));
  EXPECT_NE(ErrorOf([&] {
              LoadClientCertificate(cert_, key_);
            }).find("does not belong"),
            std::string::npos);
}

TEST_F(CertificatesTest, KeyWithPassphraseIsRefusedWithoutAsking) {
  WriteFile(key_, Encrypt(Text(pem_.key)));
  EXPECT_NE(
      ErrorOf([&] { LoadClientCertificate(cert_, key_); }).find("passphrase"),
      std::string::npos);
}

TEST_F(CertificatesTest, MissingAndUnusableFilesAreNamed) {
  const std::string missing = dir_.File("missing");
  EXPECT_NE(
      ErrorOf([&] { LoadClientCertificate(missing, key_); }).find(missing),
      std::string::npos);
  EXPECT_NE(ErrorOf([&] { LoadTrustList(key_); }).find(key_),
            std::string::npos);
}

TEST_F(CertificatesTest, TrustListTakesEveryCertificateOfAFile) {
  const TestCertificate other =
      MakeCertificate("urn:other", opcua::CertificateFormat::PEM);
  const std::string bundle = dir_.File("bundle.pem");
  WriteFile(bundle, Text(pem_.certificate) + Text(other.certificate));
  EXPECT_EQ(LoadTrustList(bundle).size(), 2u);
}

}  // namespace
