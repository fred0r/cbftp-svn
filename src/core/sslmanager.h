#pragma once

#include <list>
#include <string>
#include <utility>

#include <openssl/ssl.h>

#include "types.h"

namespace Core {

/* Most OpenSSL handling resides in this class. */
class SSLManager {
public:
  enum class KeyAlgorithm {
    EC_prime256v1 = 0,
    SLH_DSA_SHA2_128s = 1,
    ML_DSA_44 = 2,
    ML_DSA_65 = 3,
    ML_DSA_87 = 4,
    SLH_DSA_SHA2_128f = 5,
    SLH_DSA_SHA2_192s = 6,
    SLH_DSA_SHA2_192f = 7,
    SLH_DSA_SHA2_256s = 8,
    SLH_DSA_SHA2_256f = 9,
    SLH_DSA_SHAKE_128s = 10,
    SLH_DSA_SHAKE_128f = 11,
    SLH_DSA_SHAKE_192s = 12,
    SLH_DSA_SHAKE_192f = 13,
    SLH_DSA_SHAKE_256s = 14,
    SLH_DSA_SHAKE_256f = 15
  };
  enum class TLSMinVersion { TLS_1_0 = 0, TLS_1_1 = 1, TLS_1_2 = 2, TLS_1_3 = 3 };

  /* List all the loaded certificate/private keys as binary data in DER
   * format.
   */
  static std::list<std::pair<BinaryData, BinaryData>> certKeyPairs();

  /* Load a cert/key pair into OpenSSL by providing binary data.
   * The data can be either in PEM or DER format. */
  static bool addCertKeyPair(const BinaryData& key, const BinaryData& cert);

  /* Clear all loaded cert/key pairs */
  static void clearCertKeyPairs();

  /* Must be called by every thread intending to issue OpenSSL commands */
  static void init();

  /* When linking OpenSSL statically, this must be called by every thread
   * that has issued OpenSSL commands
   */
  static void cleanupThread();

  /* Free global OpenSSL resources */
  static void cleanup();

  static SSL_CTX* getClientSSLCTX();
  static SSL_CTX* getServerSSLCTX();
  static bool addCertKeyPair(EVP_PKEY* pkey, X509* x509);
  static const char* getCipher(SSL* ssl);
  static std::string getTLSGroup(SSL* ssl);
  static std::string getPeerCertificateSignature(SSL* ssl);
  static std::string version();
  static std::string sslErrorToString(int error);
  static bool isAbruptDisconnectError(unsigned long e);

  static KeyAlgorithm getKeyAlgorithm();
  static void setKeyAlgorithm(KeyAlgorithm algo);
  static bool isKeyAlgorithmAvailable(KeyAlgorithm algo);

  static TLSMinVersion getMinTLSVersion();
  static void setMinTLSVersion(TLSMinVersion version);
  static std::string getCipherList();
  static bool setCipherList(const std::string& ciphers);
  static std::string getCipherSuites();
  static bool setCipherSuites(const std::string& ciphersuites);
  static std::string getTLSGroups();
  static bool setTLSGroups(const std::string& groups);
  static std::string getTLSSignatureAlgorithms();
  static bool setTLSSignatureAlgorithms(const std::string& sigalgs);

private:
  static KeyAlgorithm keyalgorithm;
};

} // namespace Core
