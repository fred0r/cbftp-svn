#include "sslmanager.h"

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <vector>

#include <openssl/asn1.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/sslerr.h>
#endif
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/rand.h>
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
#include <openssl/provider.h>
#endif
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "util.h"
#include "logger.h"


namespace Core {

// These can be supplied as -D parameters while compiling to change default
// built-in certificate values.
#ifndef CERT_COUNTRY
#define CERT_COUNTRY "AQ"
#endif

#ifndef CERT_CORP
#define CERT_CORP "localhost"
#endif

#ifndef CERT_FQDN
#define CERT_FQDN "localhost"
#endif

#ifndef CERT_DAYS
#define CERT_DAYS 365
#endif

namespace {

const int ELLIPTIC_CURVE = NID_X9_62_prime256v1;

std::recursive_mutex g_lock;

std::string SSLErrors() {
  std::string errstr;
  unsigned long err = 0;
  while ((err = ERR_get_error())) {
    std::string current = ERR_error_string(err, nullptr);
    errstr += (errstr.length() ? "," : "") + current;
  }
  return errstr;
}

struct SSLContextInfo {
  SSLContextInfo() : ctx(nullptr), pkey(nullptr), cert(nullptr) {}
  SSLContextInfo(SSL_CTX* ctx, EVP_PKEY* pkey, X509* cert) : ctx(ctx), pkey(pkey) , cert(cert) {}
  SSL_CTX* ctx;
  EVP_PKEY* pkey;
  X509* cert;
};

bool g_initialized = false;
SSL_CTX* g_clientcontext;
std::list<SSLContextInfo> g_contexts;
std::map<std::string, SSLContextInfo&> g_contexthosts;
SSLManager::TLSMinVersion g_minversion = SSLManager::TLSMinVersion::TLS_1_2;
std::string g_cipherlist;
std::string g_ciphersuites;
std::string g_groups;
std::string g_sigalgs;

bool applyContextPolicy(SSL_CTX* ctx, SSLManager::TLSMinVersion version, const std::string& ciphers,
  const std::string& suites, const std::string& groups, const std::string& sigalgs) {
  if (!ctx) {
    return false;
  }
  bool ok = true;
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
  int minproto = TLS1_VERSION;
  switch (version) {
    case SSLManager::TLSMinVersion::TLS_1_0:
      minproto = TLS1_VERSION;
      break;
    case SSLManager::TLSMinVersion::TLS_1_1:
      minproto = TLS1_1_VERSION;
      break;
    case SSLManager::TLSMinVersion::TLS_1_2:
      minproto = TLS1_2_VERSION;
      break;
    case SSLManager::TLSMinVersion::TLS_1_3:
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
      minproto = TLS1_3_VERSION;
#else
      getLogger()->log("SSLManager", "TLS 1.3 minimum is not supported by this OpenSSL version.", LogLevel::ERROR);
      ok = false;
#endif
      break;
  }
  if (SSL_CTX_set_min_proto_version(ctx, minproto) != 1) {
    getLogger()->log("SSLManager", "SSL_CTX_set_min_proto_version failed: " + SSLErrors(), LogLevel::ERROR);
    ok = false;
  }
#else
  long options = 0;
  if (version > SSLManager::TLSMinVersion::TLS_1_0) options |= SSL_OP_NO_TLSv1;
#ifdef SSL_OP_NO_TLSv1_1
  if (version > SSLManager::TLSMinVersion::TLS_1_1) options |= SSL_OP_NO_TLSv1_1;
#endif
#ifdef SSL_OP_NO_TLSv1_2
  if (version > SSLManager::TLSMinVersion::TLS_1_2) options |= SSL_OP_NO_TLSv1_2;
#endif
  SSL_CTX_set_options(ctx, options);
  if (version == SSLManager::TLSMinVersion::TLS_1_3) {
    getLogger()->log("SSLManager", "TLS 1.3 minimum is not supported by this OpenSSL version.", LogLevel::ERROR);
    ok = false;
  }
#endif
  std::string useciphers = ciphers.empty() ? "DEFAULT" : ciphers;
  if (SSL_CTX_set_cipher_list(ctx, useciphers.c_str()) != 1) {
    getLogger()->log("SSLManager", "SSL_CTX_set_cipher_list failed for '" + useciphers + "': " + SSLErrors(), LogLevel::ERROR);
    ok = false;
  }
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
  if (!suites.empty()) {
    if (SSL_CTX_set_ciphersuites(ctx, suites.c_str()) != 1) {
      getLogger()->log("SSLManager", "SSL_CTX_set_ciphersuites failed for '" + suites + "': " + SSLErrors(), LogLevel::ERROR);
      ok = false;
    }
  }
#else
  if (!suites.empty()) {
    getLogger()->log("SSLManager", "TLS 1.3 ciphersuites are not supported by this OpenSSL version.", LogLevel::ERROR);
    ok = false;
  }
#endif
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
  if (!groups.empty()) {
    if (SSL_CTX_set1_groups_list(ctx, groups.c_str()) <= 0) {
      getLogger()->log("SSLManager", "SSL_CTX_set1_groups_list failed for '" + groups + "': " + SSLErrors(), LogLevel::ERROR);
      ok = false;
    }
  }
#else
  if (!groups.empty()) {
    getLogger()->log("SSLManager", "TLS groups are not supported by this OpenSSL version.", LogLevel::ERROR);
    ok = false;
  }
#endif
#if OPENSSL_VERSION_NUMBER >= 0x10002000L
  if (!sigalgs.empty()) {
    if (SSL_CTX_set1_sigalgs_list(ctx, sigalgs.c_str()) <= 0) {
      getLogger()->log("SSLManager", "SSL_CTX_set1_sigalgs_list failed for '" + sigalgs + "': " + SSLErrors(), LogLevel::ERROR);
      ok = false;
    }
  }
#else
  if (!sigalgs.empty()) {
    getLogger()->log("SSLManager", "TLS signature algorithms are not supported by this OpenSSL version.", LogLevel::ERROR);
    ok = false;
  }
#endif
  return ok;
}

bool validateTLSGroups(const std::string& groups) {
  if (groups.empty()) {
    return true;
  }
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
  SSL_CTX* ctx = SSL_CTX_new(TLS_method());
  if (!ctx) {
    getLogger()->log("SSLManager", "SSL_CTX_new failed while validating TLS groups: " + SSLErrors(), LogLevel::ERROR);
    return false;
  }
  bool ok = SSL_CTX_set1_groups_list(ctx, groups.c_str()) > 0;
  if (!ok) {
    getLogger()->log("SSLManager", "Invalid TLS group list '" + groups + "': " + SSLErrors(), LogLevel::ERROR);
  }
  SSL_CTX_free(ctx);
  return ok;
#else
  getLogger()->log("SSLManager", "TLS groups are not supported by this OpenSSL version.", LogLevel::ERROR);
  return false;
#endif
}

bool validateTLSSignatureAlgorithms(const std::string& sigalgs) {
  if (sigalgs.empty()) {
    return true;
  }
#if OPENSSL_VERSION_NUMBER >= 0x10002000L
  SSL_CTX* ctx = SSL_CTX_new(TLS_method());
  if (!ctx) {
    getLogger()->log("SSLManager", "SSL_CTX_new failed while validating TLS signature algorithms: " + SSLErrors(),
                     LogLevel::ERROR);
    return false;
  }
  bool ok = SSL_CTX_set1_sigalgs_list(ctx, sigalgs.c_str()) > 0;
  if (!ok) {
    getLogger()->log("SSLManager", "Invalid TLS signature algorithm list '" + sigalgs + "': " + SSLErrors(),
                     LogLevel::ERROR);
  }
  SSL_CTX_free(ctx);
  return ok;
#else
  getLogger()->log("SSLManager", "TLS signature algorithms are not supported by this OpenSSL version.", LogLevel::ERROR);
  return false;
#endif
}

bool applyPolicyToAllContexts() {
  bool ok = true;
  if (g_clientcontext) {
    ok = applyContextPolicy(g_clientcontext, g_minversion, g_cipherlist, g_ciphersuites, g_groups, g_sigalgs) && ok;
  }
  for (auto& context : g_contexts) {
    ok = applyContextPolicy(context.ctx, g_minversion, g_cipherlist, g_ciphersuites, g_groups, g_sigalgs) && ok;
  }
  return ok;
}

#if OPENSSL_VERSION_NUMBER < 0x10100000L
std::vector<std::mutex> g_ssllocks;
void sslLockingCallback(int mode, int n, const char*, int) {
  if (mode & CRYPTO_LOCK) {
    g_ssllocks[n].lock();
  }
  else {
    g_ssllocks[n].unlock();
  }
}

pthread_t sslThreadIdCallback() {
  return pthread_self();
}
#endif

EVP_PKEY* createPrivateKeyEC() {
  assert(g_initialized);
  EVP_PKEY* pkey = nullptr;
#if OPENSSL_VERSION_NUMBER < 0x10100000L
  EC_KEY* eckey = EC_KEY_new_by_curve_name(ELLIPTIC_CURVE);
  if (!eckey) {
    getLogger()->log("SSLManager", "Creating EC KEY failed: " + SSLErrors(), LogLevel::ERROR);
    return nullptr;
  }
  EC_KEY_set_asn1_flag(eckey, OPENSSL_EC_NAMED_CURVE);
  if (!EC_KEY_generate_key(eckey)) {
    getLogger()->log("SSLManager", "Generating EC KEY failed: " + SSLErrors(), LogLevel::ERROR);
    EC_KEY_free(eckey);
    return nullptr;
  }
  pkey = EVP_PKEY_new();
  if (!pkey) {
    getLogger()->log("SSLManager", "Creating EVP PKEY failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_free(pkey);
    EC_KEY_free(eckey);
    return nullptr;
  }
  if (!EVP_PKEY_assign_EC_KEY(pkey, eckey)) {
    getLogger()->log("SSLManager", "Assigning EC KEY to EVP KEY failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_free(pkey);
    EC_KEY_free(eckey);
    return nullptr;
  }
#else
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
  if (!ctx) {
    getLogger()->log("SSLManager", "EVP_PKEY_CTX_new_id failed: " + SSLErrors(), LogLevel::ERROR);
    return nullptr;
  }
  if (EVP_PKEY_paramgen_init(ctx) < 1) {
    getLogger()->log("SSLManager", "EVP_PKEY_paramgen_init failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_CTX_free(ctx);
    return nullptr;
  }
  if (EVP_PKEY_keygen_init(ctx) < 1) {
    getLogger()->log("SSLManager", "EVP_PKEY_keygen_init failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_CTX_free(ctx);
    return nullptr;
  }
  if (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, ELLIPTIC_CURVE) < 1) {
    getLogger()->log("SSLManager", "EVP_PKEY_CTX_set_ec_paramgen_curve_nid failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_CTX_free(ctx);
    return nullptr;
  }
  if (EVP_PKEY_keygen(ctx, &pkey) < 1) {
    getLogger()->log("SSLManager", "EVP_PKEY_keygen failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_CTX_free(ctx);
    return nullptr;
  }
  EVP_PKEY_CTX_free(ctx);
#endif
  return pkey;
}

#if OPENSSL_VERSION_NUMBER >= 0x30500000L
int keyAlgorithmToEVPType(SSLManager::KeyAlgorithm algo) {
  switch (algo) {
    case SSLManager::KeyAlgorithm::SLH_DSA_SHA2_128s: return EVP_PKEY_SLH_DSA_SHA2_128S;
    case SSLManager::KeyAlgorithm::ML_DSA_44: return EVP_PKEY_ML_DSA_44;
    case SSLManager::KeyAlgorithm::ML_DSA_87: return EVP_PKEY_ML_DSA_87;
    case SSLManager::KeyAlgorithm::SLH_DSA_SHA2_256s: return EVP_PKEY_SLH_DSA_SHA2_256S;
    default: return NID_undef;
  }
}

EVP_PKEY* createPrivateKeyPQC(SSLManager::KeyAlgorithm algo) {
  assert(g_initialized);
  int evptype = keyAlgorithmToEVPType(algo);
  if (evptype == NID_undef) {
    return nullptr;
  }
  EVP_PKEY* pkey = nullptr;
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(evptype, nullptr);
  if (!ctx) {
    getLogger()->log("SSLManager", "EVP_PKEY_CTX_new_id for PQC algorithm failed: " + SSLErrors(), LogLevel::ERROR);
    return nullptr;
  }
  if (EVP_PKEY_keygen_init(ctx) < 1) {
    getLogger()->log("SSLManager", "EVP_PKEY_keygen_init for PQC algorithm failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_CTX_free(ctx);
    return nullptr;
  }
  if (EVP_PKEY_keygen(ctx, &pkey) < 1) {
    getLogger()->log("SSLManager", "EVP_PKEY_keygen for PQC algorithm failed: " + SSLErrors(), LogLevel::ERROR);
    EVP_PKEY_CTX_free(ctx);
    return nullptr;
  }
  EVP_PKEY_CTX_free(ctx);
  return pkey;
}

bool isPQCKeyAlgorithmTypeAvailable(SSLManager::KeyAlgorithm algo) {
  int evptype = keyAlgorithmToEVPType(algo);
  if (evptype == NID_undef) {
    return false;
  }
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(evptype, nullptr);
  if (!ctx) {
    ERR_clear_error();
    return false;
  }
  bool ok = EVP_PKEY_keygen_init(ctx) >= 1;
  EVP_PKEY_CTX_free(ctx);
  ERR_clear_error();
  return ok;
}
#endif

EVP_PKEY* createPrivateKey() {
  SSLManager::KeyAlgorithm algo = SSLManager::getKeyAlgorithm();
  if (algo != SSLManager::KeyAlgorithm::EC_prime256v1) {
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
    EVP_PKEY* key = createPrivateKeyPQC(algo);
    if (key) return key;
    getLogger()->log("SSLManager", "PQC key generation failed, falling back to EC", LogLevel::WARNING);
    SSLManager::setKeyAlgorithm(SSLManager::KeyAlgorithm::EC_prime256v1);
#endif
  }
  return createPrivateKeyEC();
}

bool addExtension(X509* x509, int nid, const char* value) {
  X509V3_CTX v3ctx;
  X509V3_set_ctx_nodb(&v3ctx);
  X509V3_set_ctx(&v3ctx, x509, x509, nullptr, nullptr, 0);
  X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3ctx, nid, const_cast<char*>(value));
  if (!ext) {
    getLogger()->log("SSLManager", "X509V3_EXT_conf_nid failed for extension " + std::to_string(nid) + ": " + SSLErrors(),
      LogLevel::ERROR);
    return false;
  }
  bool ok = X509_add_ext(x509, ext, -1) == 1;
  X509_EXTENSION_free(ext);
  if (!ok) {
    getLogger()->log("SSLManager", "X509_add_ext failed: " + SSLErrors(), LogLevel::ERROR);
  }
  return ok;
}

X509* createSelfSignedCertificate(EVP_PKEY* pkey) {
  assert(g_initialized);
  if (!pkey) {
    getLogger()->log("SSLManager", "Cannot create certificate without a private key.", LogLevel::ERROR);
    return nullptr;
  }
  X509* x509 = X509_new();
  if (!x509) {
    getLogger()->log("SSLManager", "X509_new failed: " + SSLErrors(), LogLevel::ERROR);
    return nullptr;
  }
  if (X509_set_version(x509, 2) != 1) {
    getLogger()->log("SSLManager", "X509_set_version failed: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  unsigned char serialbytes[16];
  if (RAND_bytes(serialbytes, sizeof(serialbytes)) != 1) {
    getLogger()->log("SSLManager", "RAND_bytes failed for certificate serial: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  serialbytes[0] &= 0x7f;
  if (serialbytes[0] == 0) {
    serialbytes[0] = 1;
  }
  BIGNUM* serialbn = BN_bin2bn(serialbytes, sizeof(serialbytes), nullptr);
  if (!serialbn || !BN_to_ASN1_INTEGER(serialbn, X509_get_serialNumber(x509))) {
    getLogger()->log("SSLManager", "Failed to set certificate serial number: " + SSLErrors(), LogLevel::ERROR);
    BN_free(serialbn);
    X509_free(x509);
    return nullptr;
  }
  BN_free(serialbn);
  X509_gmtime_adj(X509_get_notBefore(x509), 0);
  X509_gmtime_adj(X509_get_notAfter(x509), 86400L * CERT_DAYS);
  X509_NAME* name = const_cast<X509_NAME*>(X509_get_subject_name(x509));
  if (!name) {
    getLogger()->log("SSLManager", "X509_get_subject_name failed: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  if (!X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, (unsigned char*)CERT_COUNTRY, -1, -1, 0) ||
      !X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (unsigned char*)CERT_CORP, -1, -1, 0) ||
      !X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char*)CERT_FQDN, -1, -1, 0))
  {
    getLogger()->log("SSLManager", "X509_NAME_add_entry_by_txt failed: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  if (!X509_set_issuer_name(x509, name)) {
    getLogger()->log("SSLManager", "X509_set_issuer_name failed: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  if (!X509_set_pubkey(x509, pkey)) {
    getLogger()->log("SSLManager", "X509_set_pubkey failed: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  std::string sanstr;
  unsigned char ipbuf[16];
  if (inet_pton(AF_INET, CERT_FQDN, ipbuf) == 1 || inet_pton(AF_INET6, CERT_FQDN, ipbuf) == 1) {
    sanstr = std::string("IP:") + CERT_FQDN;
  }
  else {
    sanstr = std::string("DNS:") + CERT_FQDN;
  }
  SSLManager::KeyAlgorithm algo = SSLManager::getKeyAlgorithm();
  bool pqc = algo != SSLManager::KeyAlgorithm::EC_prime256v1;
  if (!addExtension(x509, NID_basic_constraints, "critical,CA:FALSE") ||
      !addExtension(x509, NID_key_usage, pqc ? "critical,digitalSignature" : "critical,digitalSignature,keyAgreement") ||
      !addExtension(x509, NID_ext_key_usage, "serverAuth") ||
      !addExtension(x509, NID_subject_alt_name, sanstr.c_str()))
  {
    X509_free(x509);
    return nullptr;
  }
  const EVP_MD* signmd = pqc ? nullptr : EVP_sha256();
  if (!X509_sign(x509, pkey, signmd)) {
    getLogger()->log("SSLManager", "X509_sign failed: " + SSLErrors(), LogLevel::ERROR);
    X509_free(x509);
    return nullptr;
  }
  return x509;
}

std::string ip2Str(const ASN1_OCTET_STRING* ip) {
#if OPENSSL_VERSION_NUMBER >= 0x40100000L
  size_t iplen = ASN1_STRING_get_length(ip);
#else
  int iplen = ASN1_STRING_length(ip);
#endif
  socklen_t addrlen = iplen == 4 ? INET_ADDRSTRLEN : INET6_ADDRSTRLEN;
  char buf[INET6_ADDRSTRLEN];
  if (!inet_ntop(iplen == 4 ? AF_INET : AF_INET6, ASN1_STRING_get0_data(ip), buf, addrlen)) {
    getLogger()->log("SSLManager", "inet_ntop failed: " + util::getStrError(errno), LogLevel::ERROR);
    return "";
  }
  return buf;
}

std::list<std::string> getCertSubjectAltNames(X509* cert) {
  std::list<std::string> hostNames;
  STACK_OF(GENERAL_NAME)* sans = (STACK_OF(GENERAL_NAME)*)X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr);
  if (sans) {
    int numSANNames = sk_GENERAL_NAME_num(sans);
    for (int i = 0; i < numSANNames; i++) {
      const GENERAL_NAME* currentName = sk_GENERAL_NAME_value(sans, i);
      if (currentName->type == GEN_DNS) {
        unsigned char* host;
        int len = ASN1_STRING_to_UTF8(&host, currentName->d.dNSName);
        if (len >= 0) {
          if (len > 0) {
            hostNames.push_back((char*)host);
          }
          OPENSSL_free(host);
        }
      }
      else if (currentName->type == GEN_IPADD) {
        std::string ip = ip2Str(currentName->d.iPAddress);
        if (ip.length())
        {
            hostNames.push_back(ip);
        }
      }
    }
  }
  return hostNames;
}

std::string getCertCommonName(X509* cert) {
  const X509_NAME* subjectName = X509_get_subject_name(cert);
  if (!subjectName) {
    getLogger()->log("SSLManager", "X509_get_subject_name failed.", LogLevel::ERROR);
    return "";
  }
  int idx = X509_NAME_get_index_by_NID(subjectName, NID_commonName, -1);
  const X509_NAME_ENTRY* entry = X509_NAME_get_entry(subjectName, idx);
  if (entry) {
    const ASN1_STRING* entryData = X509_NAME_ENTRY_get_data(entry);
    if (entryData) {
      unsigned char* host;
      int length = ASN1_STRING_to_UTF8(&host, entryData);
      if (length >= 0) {
        std::string hostString((char*)host);
        OPENSSL_free(host);
        return hostString;
      }
    }
  }
  return "";
}


std::list<std::string> getHostNamesFromCertificate(X509* cert) {
  std::list<std::string> names = getCertSubjectAltNames(cert);
  if (!names.size()) {
    std::string commonName = getCertCommonName(cert);
    if (commonName.length()) {
      names.push_back(commonName);
    }
  }
  return names;
}

} // namespace

SSLManager::KeyAlgorithm SSLManager::keyalgorithm = KeyAlgorithm::EC_prime256v1;

int earlyCallback(SSL* ssl, int* alarm, void* arg) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  const char* name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  std::map<std::string, SSLContextInfo&>::const_iterator it;
  if (name != nullptr) {
    getLogger()->log("SSLManager", std::string("TLS SNI: ") + name, LogLevel::DEBUG);
    if ((it = g_contexthosts.find(name)) != g_contexthosts.end()) {
      getLogger()->log("SSLManager", std::string("Host string ") + name + " matches certificate string " + name +
                             ", switching context", LogLevel::DEBUG);
      if (!SSL_set_SSL_CTX(ssl, it->second.ctx)) {
        getLogger()->log("SSLManager", "SSL_set_SSL_CTX failed: " + SSLErrors(), LogLevel::ERROR);
        return 0;
      }
      return 1;
    }
    else {
      for (auto& host : g_contexthosts) {
        getLogger()->log("SSLManager", "Comparing cert string: " + host.first, LogLevel::DEBUG);
        if (util::wildcmp(host.first.c_str(), name)) {
          getLogger()->log("SSLManager", std::string("Host string ") + name + " matches certificate string " +
                                 host.first.c_str() + ", switching context", LogLevel::DEBUG);
          if (!SSL_set_SSL_CTX(ssl, host.second.ctx)) {
            getLogger()->log("SSLManager", "SSL_set_SSL_CTX failed: " + SSLErrors(), LogLevel::ERROR);
            return 0;
          }
          return 1;
        }
      }
    }
    getLogger()->log("SSLManager", "No certificate matches the requested host, using default cert.", LogLevel::DEBUG);
  }
  return 1;
}

SSL_CTX* createContext() {
#if OPENSSL_VERSION_NUMBER < 0x10100000L
  SSL_CTX* ctx = SSL_CTX_new(SSLv23_method());
#else
  SSL_CTX* ctx = SSL_CTX_new(TLS_method());
#endif
  if (!ctx) {
    getLogger()->log("SSLManager", "SSL_CTX_new failed: " + SSLErrors(), LogLevel::ERROR);
    return nullptr;
  }
  /* Avoid session ticket leakage across connections. Session IDs are still
   * used for explicit FTP TLS session reuse. */
  SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
  if (!applyContextPolicy(ctx, g_minversion, g_cipherlist, g_ciphersuites, g_groups, g_sigalgs)) {
    getLogger()->log("SSLManager", "Failed to apply TLS policy to new context.", LogLevel::ERROR);
  }
  return ctx;
}

SSL_CTX* createServerContext() {
  SSL_CTX* ctx = createContext();
  if (!ctx) {
    return nullptr;
  }
#if OPENSSL_VERSION_NUMBER < 0x10101000L
  SSL_CTX_set_tlsext_servername_callback(ctx, earlyCallback);
#else
  SSL_CTX_set_client_hello_cb(ctx, earlyCallback, nullptr);
#endif
#if OPENSSL_VERSION_NUMBER < 0x10002000L
  EC_KEY* eckey = EC_KEY_new_by_curve_name(ELLIPTIC_CURVE);
  if (!eckey) {
    getLogger()->log("SSLManager", "Creating EC KEY failed: " + SSLErrors(), LogLevel::ERROR);
    return ctx;
  }
  SSL_CTX_set_tmp_ecdh(ctx, eckey);
  EC_KEY_free(eckey);
#elif OPENSSL_VERSION_NUMBER < 0x10100000L
  SSL_CTX_set_ecdh_auto(ctx, 1);
#endif
  return ctx;
}

SSLManager::KeyAlgorithm SSLManager::getKeyAlgorithm() {
  return keyalgorithm;
}

void SSLManager::setKeyAlgorithm(KeyAlgorithm algo) {
  if (isKeyAlgorithmAvailable(algo)) {
    keyalgorithm = algo;
  }
}

bool SSLManager::isKeyAlgorithmAvailable(KeyAlgorithm algo) {
  if (algo == KeyAlgorithm::EC_prime256v1) {
    return true;
  }
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
  return isPQCKeyAlgorithmTypeAvailable(algo);
#else
  (void)algo;
  return false;
#endif
}

SSLManager::TLSMinVersion SSLManager::getMinTLSVersion() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  return g_minversion;
}

void SSLManager::setMinTLSVersion(TLSMinVersion version) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  g_minversion = version;
  if (!applyPolicyToAllContexts()) {
    getLogger()->log("SSLManager", "Failed to apply minimum TLS version to existing contexts.", LogLevel::ERROR);
  }
}

std::string SSLManager::getCipherList() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  return g_cipherlist;
}

bool SSLManager::setCipherList(const std::string& ciphers) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  std::string old = g_cipherlist;
  g_cipherlist = ciphers;
  if (!applyPolicyToAllContexts()) {
    g_cipherlist = old;
    applyPolicyToAllContexts();
    return false;
  }
  return true;
}

std::string SSLManager::getCipherSuites() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  return g_ciphersuites;
}

bool SSLManager::setCipherSuites(const std::string& ciphersuites) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  std::string old = g_ciphersuites;
  g_ciphersuites = ciphersuites;
  if (!applyPolicyToAllContexts()) {
    g_ciphersuites = old;
    applyPolicyToAllContexts();
    return false;
  }
  return true;
}

std::string SSLManager::getTLSGroups() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  return g_groups;
}

bool SSLManager::setTLSGroups(const std::string& groups) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  if (!validateTLSGroups(groups)) {
    return false;
  }
  std::string old = g_groups;
  g_groups = groups;
  if (!applyPolicyToAllContexts()) {
    g_groups = old;
    applyPolicyToAllContexts();
    return false;
  }
  return true;
}

std::string SSLManager::getTLSSignatureAlgorithms() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  return g_sigalgs;
}

bool SSLManager::setTLSSignatureAlgorithms(const std::string& sigalgs) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  if (!validateTLSSignatureAlgorithms(sigalgs)) {
    return false;
  }
  std::string old = g_sigalgs;
  g_sigalgs = sigalgs;
  if (!applyPolicyToAllContexts()) {
    g_sigalgs = old;
    applyPolicyToAllContexts();
    return false;
  }
  return true;
}

bool SSLManager::isValidTLSGroups(const std::string& groups) {
  return validateTLSGroups(groups);
}

bool SSLManager::isValidTLSSignatureAlgorithms(const std::string& sigalgs) {
  return validateTLSSignatureAlgorithms(sigalgs);
}

bool SSLManager::applyTLSPolicyToSSL(SSL* ssl, const TLSPolicy& policy) {
  if (!ssl || policy.useglobal) {
    return true;
  }
  if (policy.minversion >= 0) {
    int minproto = TLS1_VERSION;
    switch (policy.minversion) {
      case 0:
        minproto = TLS1_VERSION;
        break;
      case 1:
        minproto = TLS1_1_VERSION;
        break;
      case 2:
        minproto = TLS1_2_VERSION;
        break;
      case 3:
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
        minproto = TLS1_3_VERSION;
#else
        getLogger()->log("SSLManager", "TLS 1.3 minimum is not supported by this OpenSSL version.", LogLevel::ERROR);
        return false;
#endif
        break;
      default:
        getLogger()->log("SSLManager", "Invalid per-site minimum TLS version.", LogLevel::ERROR);
        return false;
    }
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    if (SSL_set_min_proto_version(ssl, minproto) != 1) {
      getLogger()->log("SSLManager", "SSL_set_min_proto_version failed for site TLS policy: " + SSLErrors(), LogLevel::ERROR);
      return false;
    }
#else
    if (minproto == TLS1_3_VERSION) {
      getLogger()->log("SSLManager", "TLS 1.3 minimum is not supported by this OpenSSL version.", LogLevel::ERROR);
      return false;
    }
    long options = 0;
    if (policy.minversion > 0) options |= SSL_OP_NO_TLSv1;
#ifdef SSL_OP_NO_TLSv1_1
    if (policy.minversion > 1) options |= SSL_OP_NO_TLSv1_1;
#endif
#ifdef SSL_OP_NO_TLSv1_2
    if (policy.minversion > 2) options |= SSL_OP_NO_TLSv1_2;
#endif
    SSL_set_options(ssl, options);
#endif
  }
  if (!policy.groups.empty()) {
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    if (SSL_set1_groups_list(ssl, policy.groups.c_str()) <= 0) {
      getLogger()->log("SSLManager", "SSL_set1_groups_list failed for site TLS policy '" + policy.groups + "': " + SSLErrors(),
                       LogLevel::ERROR);
      return false;
    }
#else
    getLogger()->log("SSLManager", "TLS groups are not supported by this OpenSSL version.", LogLevel::ERROR);
    return false;
#endif
  }
  if (!policy.sigalgs.empty()) {
#if OPENSSL_VERSION_NUMBER >= 0x10002000L
    if (SSL_set1_sigalgs_list(ssl, policy.sigalgs.c_str()) <= 0) {
      getLogger()->log("SSLManager", "SSL_set1_sigalgs_list failed for site TLS policy '" + policy.sigalgs + "': " + SSLErrors(),
                       LogLevel::ERROR);
      return false;
    }
#else
    getLogger()->log("SSLManager", "TLS signature algorithms are not supported by this OpenSSL version.", LogLevel::ERROR);
    return false;
#endif
  }
  return true;
}

void SSLManager::init() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  if (g_initialized) {
    return;
  }
  g_initialized = true;
#if OPENSSL_VERSION_NUMBER < 0x10100000L
  g_ssllocks = std::vector<std::mutex>(CRYPTO_num_locks());
  CRYPTO_set_locking_callback(sslLockingCallback);
  CRYPTO_set_id_callback(sslThreadIdCallback);
  SSL_library_init();
  SSL_load_error_strings();
#endif
  g_clientcontext = createContext();
}

void SSLManager::cleanupThread() {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
  OPENSSL_thread_stop();
#endif
}

void SSLManager::cleanup() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  if (g_clientcontext) {
    SSL_CTX_free(g_clientcontext);
    g_clientcontext = nullptr;
  }
  clearCertKeyPairs();
}

SSL_CTX* SSLManager::getClientSSLCTX() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  assert(g_initialized);
  return g_clientcontext;
}

SSL_CTX* SSLManager::getServerSSLCTX()
{
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  assert(g_initialized);
  if (!g_contexts.size()) {
    getLogger()->log("SSLManager", "Creating private key and self-signed certificate...", LogLevel::INFO);
    EVP_PKEY* pkey = createPrivateKey();
    X509* x509 = createSelfSignedCertificate(pkey);
    if (!SSLManager::addCertKeyPair(pkey, x509)) {
      return nullptr;
    }
  }
  return g_contexts.front().ctx;
}

std::list<std::pair<BinaryData, BinaryData>> SSLManager::certKeyPairs() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  std::list<std::pair<BinaryData, BinaryData>> pairs;
  for (auto& context : g_contexts) {
    BinaryData keydata, certdata;
    int bufsize = i2d_PrivateKey(context.pkey, nullptr);
    if (bufsize < 0) {
      getLogger()->log("SSLManager", "i2d_PrivateKey failed: " + SSLErrors(), LogLevel::ERROR);
      continue;
    }
    keydata.resize(bufsize);
    unsigned char* buf = &keydata[0];
    if (i2d_PrivateKey(context.pkey, &buf) < 0) {
      getLogger()->log("SSLManager", "i2d_PrivateKey failed: " + SSLErrors(), LogLevel::ERROR);
      continue;
    }
    bufsize = i2d_X509(context.cert, nullptr);
    if (bufsize < 0) {
      getLogger()->log("SSLManager", "i2d_X509 failed: " + SSLErrors(), LogLevel::ERROR);
      continue;
    }
    certdata.resize(bufsize);
    buf = &certdata[0];
    if (i2d_X509(context.cert, &buf) < 0) {
      getLogger()->log("SSLManager", "i2d_X509 failed: " + SSLErrors(), LogLevel::ERROR);
      continue;
    }
    pairs.emplace_back(keydata, certdata);
  }
  return pairs;
}

bool SSLManager::addCertKeyPair(const BinaryData& key, const BinaryData& cert) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  assert(g_initialized);
  if (key.empty() || cert.empty()) {
    getLogger()->log("SSLManager", "Empty certificate or key data.", LogLevel::ERROR);
    return false;
  }
  const unsigned char* bufStart = &cert[0];
  X509* x509 = d2i_X509(nullptr, &bufStart, cert.size());
  if (!x509) { // PEM format?
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) {
      getLogger()->log("SSLManager", "BIO_new failed.", LogLevel::ERROR);
      return false;
    }
    if (!(BIO_write(bio, &cert[0], cert.size()) > 0)) {
      getLogger()->log("SSLManager", "BIO_write failed.", LogLevel::ERROR);
      BIO_free(bio);
      return false;
    }
    x509 = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!x509) {
      getLogger()->log("SSLManager", "Error while parsing certificate: " + SSLErrors(), LogLevel::ERROR);
      return false;
    }
  }
  bufStart = &key[0];
  EVP_PKEY* pkey = d2i_AutoPrivateKey(nullptr, &bufStart, key.size());
  if (!pkey) { // PEM format?
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) {
      getLogger()->log("SSLManager", "BIO_new failed.", LogLevel::ERROR);
      X509_free(x509);
      return false;
    }
    if (!(BIO_write(bio, &key[0], key.size()) > 0)) {
      getLogger()->log("SSLManager", "BIO_write failed.", LogLevel::ERROR);
      BIO_free(bio);
      X509_free(x509);
      return false;
    }
    pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!pkey) {
      getLogger()->log("SSLManager", "Error while parsing private key: " + SSLErrors(), LogLevel::ERROR);
      X509_free(x509);
      return false;
    }
  }
  return addCertKeyPair(pkey, x509);
}

bool SSLManager::addCertKeyPair(EVP_PKEY* pkey, X509* x509) {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  assert(g_initialized);
  if (x509 == nullptr || pkey == nullptr) {
    if (x509 != nullptr) {
      X509_free(x509);
    }
    if (pkey != nullptr) {
      EVP_PKEY_free(pkey);
    }
    return false;
  }
  SSL_CTX* ctx = createServerContext();
  if (!ctx) {
    X509_free(x509);
    EVP_PKEY_free(pkey);
    return false;
  }
  if (SSL_CTX_use_certificate(ctx, x509) != 1) {
    getLogger()->log("SSLManager", "Error while applying certificate: " + SSLErrors(), LogLevel::ERROR);
    SSL_CTX_free(ctx);
    X509_free(x509);
    EVP_PKEY_free(pkey);
    return false;
  }
  if (SSL_CTX_use_PrivateKey(ctx, pkey) != 1) {
    getLogger()->log("SSLManager", "Error while applying private key: " + SSLErrors(), LogLevel::ERROR);
    SSL_CTX_free(ctx);
    X509_free(x509);
    EVP_PKEY_free(pkey);
    return false;
  }
  std::list<std::string> hostNames = getHostNamesFromCertificate(x509);
  g_contexts.push_back(SSLContextInfo(ctx, pkey, x509));
  for (auto& hostName : hostNames) {
    std::pair<std::string, SSLContextInfo&> pair(hostName, g_contexts.back());
    g_contexthosts.insert(pair);
  }
  return true;
}

void SSLManager::clearCertKeyPairs() {
  std::lock_guard<std::recursive_mutex> lock(g_lock);
  for (auto& context : g_contexts) {
    SSL_CTX_free(context.ctx);
    X509_free(context.cert);
    EVP_PKEY_free(context.pkey);
  }
  g_contexthosts.clear();
  g_contexts.clear();
}

const char* SSLManager::getCipher(SSL* ssl) {
  const SSL_CIPHER* cipher = ssl ? SSL_get_current_cipher(ssl) : nullptr;
  return cipher ? SSL_CIPHER_get_name(cipher) : "";
}

std::string SSLManager::getTLSGroup(SSL* ssl) {
  if (!ssl) {
    return "";
  }
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
  const char* group = SSL_get0_group_name(ssl);
  if (group != nullptr) {
    return group;
  }
#endif
  return "";
}

std::string SSLManager::getPeerCertificateSignature(SSL* ssl) {
  if (!ssl) {
    return "";
  }
  X509* cert = SSL_get_peer_certificate(ssl);
  if (!cert) {
    return "";
  }
  int nid = X509_get_signature_nid(cert);
  X509_free(cert);
  const char* name = OBJ_nid2sn(nid);
  return name != nullptr ? name : "";
}

std::string SSLManager::version() {
#if OPENSSL_VERSION_NUMBER < 0x10100000L
  return SSLeay_version(SSLEAY_VERSION);
#else
  return OpenSSL_version(OPENSSL_VERSION);
#endif
}

std::string SSLManager::sslErrorToString(int error) {
  switch (error) {
    case SSL_ERROR_NONE:
      return "SSL_ERROR_NONE";
    case SSL_ERROR_SSL:
      return "SSL_ERROR_SSL";
    case SSL_ERROR_WANT_READ:
      return "SSL_ERROR_WANT_READ";
    case SSL_ERROR_WANT_WRITE:
      return "SSL_ERROR_WANT_WRITE";
    case SSL_ERROR_WANT_X509_LOOKUP:
      return "SSL_ERROR_WANT_X509_LOOKUP";
    case SSL_ERROR_SYSCALL:
      return "SSL_ERROR_SYSCALL";
    case SSL_ERROR_ZERO_RETURN:
      return "SSL_ERROR_ZERO_RETURN";
    case SSL_ERROR_WANT_CONNECT:
      return "SSL_ERROR_WANT_CONNECT";
    case SSL_ERROR_WANT_ACCEPT:
      return "SSL_ERROR_WANT_ACCEPT";
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    case SSL_ERROR_WANT_ASYNC:
      return "SSL_ERROR_WANT_ASYNC";
    case SSL_ERROR_WANT_ASYNC_JOB:
      return "SSL_ERROR_WANT_ASYNC_JOB";
#endif
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    case SSL_ERROR_WANT_CLIENT_HELLO_CB:
      return "SSL_ERROR_WANT_CLIENT_HELLO_CB";
#endif
  }
  return std::to_string(error);
}

bool SSLManager::isAbruptDisconnectError(unsigned long e) {
#if OPENSSL_VERSION_NUMBER < 0x30000000L
#else
  if ((e & ERR_REASON_MASK) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
    return true;
  }
#endif
  return false;
}

} // namespace Core
