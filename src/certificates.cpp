#include "certificates.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>

namespace {

struct OpenSslDeleter {
  void operator()(BIO* bio) const { BIO_free(bio); }
  void operator()(X509* certificate) const { X509_free(certificate); }
  void operator()(EVP_PKEY* key) const { EVP_PKEY_free(key); }
  void operator()(GENERAL_NAMES* names) const { GENERAL_NAMES_free(names); }
};
using BioPtr = std::unique_ptr<BIO, OpenSslDeleter>;
using X509Ptr = std::unique_ptr<X509, OpenSslDeleter>;
using KeyPtr = std::unique_ptr<EVP_PKEY, OpenSslDeleter>;
using GeneralNamesPtr = std::unique_ptr<GENERAL_NAMES, OpenSslDeleter>;

std::string ReadFile(const std::string& path, const char* what) {
  std::ifstream in(path, std::ios::binary);
  std::string contents((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
  // Empty also covers a directory, which opens but yields nothing.
  if (contents.empty()) {
    throw std::runtime_error(std::string("Cannot read the ") + what + " file " +
                             path);
  }
  return contents;
}

BioPtr MakeBio(const std::string& contents) {
  return BioPtr(
      BIO_new_mem_buf(contents.data(), static_cast<int>(contents.size())));
}

// All certificates of a PEM file, or the single one of a DER file.
std::vector<X509Ptr> ParseCertificates(const std::string& contents) {
  std::vector<X509Ptr> certificates;
  const BioPtr pem = MakeBio(contents);
  while (X509Ptr certificate{
      PEM_read_bio_X509(pem.get(), nullptr, nullptr, nullptr)}) {
    certificates.push_back(std::move(certificate));
  }
  if (certificates.empty()) {
    const BioPtr der = MakeBio(contents);
    if (X509Ptr certificate{d2i_X509_bio(der.get(), nullptr)}) {
      certificates.push_back(std::move(certificate));
    }
  }
  // Reading past the last PEM block, or trying the other encoding, always
  // leaves errors in the thread's queue; a later TLS call must not find them.
  ERR_clear_error();
  return certificates;
}

std::string ToDer(const X509& certificate) {
  unsigned char* data = nullptr;
  const int size = i2d_X509(&certificate, &data);
  if (size <= 0) {
    throw std::runtime_error("Cannot encode a certificate");
  }
  std::string der(reinterpret_cast<const char*>(data),
                  static_cast<std::size_t>(size));
  OPENSSL_free(data);
  return der;
}

// Called by OpenSSL for an encrypted key. Without it OpenSSL asks on the
// terminal, which would block a script.
int RefusePassphrase(char*, int, int, void* was_asked) {
  *static_cast<bool*>(was_asked) = true;
  return -1;
}

KeyPtr ParseKey(const std::string& contents, bool& needs_passphrase) {
  const BioPtr pem = MakeBio(contents);
  KeyPtr key(PEM_read_bio_PrivateKey(pem.get(), nullptr, &RefusePassphrase,
                                     &needs_passphrase));
  if (key == nullptr && !needs_passphrase) {
    const BioPtr der = MakeBio(contents);
    key.reset(d2i_PrivateKey_bio(der.get(), nullptr));
  }
  ERR_clear_error();
  return key;
}

std::string FindApplicationUri(const X509& certificate) {
  const GeneralNamesPtr names(static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(&certificate, NID_subject_alt_name, nullptr, nullptr)));
  const int count = names == nullptr ? 0 : sk_GENERAL_NAME_num(names.get());
  for (int i = 0; i < count; ++i) {
    const GENERAL_NAME* name = sk_GENERAL_NAME_value(names.get(), i);
    if (name->type == GEN_URI) {
      const ASN1_IA5STRING* uri = name->d.uniformResourceIdentifier;
      return std::string(
          reinterpret_cast<const char*>(ASN1_STRING_get0_data(uri)),
          static_cast<std::size_t>(ASN1_STRING_length(uri)));
    }
  }
  return {};
}

}  // namespace

ClientCertificate LoadClientCertificate(const std::string& certificate_path,
                                        const std::string& key_path) {
  const std::vector<X509Ptr> certificates =
      ParseCertificates(ReadFile(certificate_path, "certificate"));
  if (certificates.empty()) {
    throw std::runtime_error("No PEM or DER certificate in " +
                             certificate_path);
  }
  const X509& certificate = *certificates.front();

  ClientCertificate result;
  result.private_key = ReadFile(key_path, "private key");
  bool needs_passphrase = false;
  const KeyPtr key = ParseKey(result.private_key, needs_passphrase);
  if (needs_passphrase) {
    throw std::runtime_error("The private key in " + key_path +
                             " is protected by a passphrase, which is not "
                             "supported; pass an unencrypted copy");
  }
  if (key == nullptr) {
    throw std::runtime_error("No PEM or DER private key in " + key_path);
  }
  const bool match = X509_check_private_key(&certificate, key.get()) == 1;
  ERR_clear_error();
  if (!match) {
    throw std::runtime_error("The private key in " + key_path +
                             " does not belong to the certificate in " +
                             certificate_path);
  }

  result.certificate_der = ToDer(certificate);
  result.application_uri = FindApplicationUri(certificate);
  return result;
}

std::vector<std::string> LoadTrustList(const std::string& path) {
  std::vector<std::string> trusted;
  for (const X509Ptr& certificate :
       ParseCertificates(ReadFile(path, "trusted certificates"))) {
    trusted.push_back(ToDer(*certificate));
  }
  if (trusted.empty()) {
    throw std::runtime_error("No PEM or DER certificate in " + path);
  }
  return trusted;
}
