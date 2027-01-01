#ifndef SRC_CERTIFICATES_H_
#define SRC_CERTIFICATES_H_

#include <string>
#include <vector>

// The client's own certificate and private key, read from files and checked
// against each other.
struct ClientCertificate {
  std::string certificate_der;
  // The key file's contents as they are, PEM or DER: open62541 reads both.
  std::string private_key;
  // The URI entry of the certificate's subjectAltName, empty when it has none.
  // A server compares it with the client's ApplicationDescription
  // (OPC UA Part 4 §6.1.3, BadCertificateUriInvalid), so the client has to
  // present itself under this URI and not under a fixed one of its own.
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/6.1.3
  std::string application_uri;
};

// Reads a certificate (the first one in the file) and its private key, each in
// PEM or DER. Throws std::runtime_error naming the file when one cannot be
// read, when the key is protected by a passphrase, or when the two do not
// belong together. Checked here because the library only reports a failed
// connection, long after the cause.
ClientCertificate LoadClientCertificate(const std::string& certificate_path,
                                        const std::string& key_path);

// Reads the certificates to trust: every one in a PEM file, or the one in a DER
// file. Returned in DER. Throws std::runtime_error when there is none.
std::vector<std::string> LoadTrustList(const std::string& path);

#endif  // SRC_CERTIFICATES_H_
