#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include "LanIdentity.h"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <memory>

namespace iiWebServer {
TlsConfiguration createLanIdentity(const std::vector<std::string> &addresses) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", size_t(2048)), EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    if (!key || !cert || !X509_set_version(cert.get(), 2)
        || !ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1)
        || !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60)
        || !X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400)
        || !X509_set_pubkey(cert.get(), key.get())) return {};
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subject(X509_NAME_new(), X509_NAME_free);
    if (!subject || !X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char *>("Society local device"), -1, -1, 0)
        || !X509_set_subject_name(cert.get(), subject.get()) || !X509_set_issuer_name(cert.get(), subject.get())) return {};
    std::vector<std::string> names; for (const auto &address : addresses) names.push_back("IP:" + address);
    const auto add = [&](int nid, const std::string &value) {
        std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
            X509V3_EXT_conf_nid(nullptr, nullptr, nid, value.data()), X509_EXTENSION_free);
        return extension && X509_add_ext(cert.get(), extension.get(), -1);
    };
    if (!add(NID_basic_constraints, "critical,CA:FALSE") || !add(NID_key_usage, "critical,digitalSignature,keyEncipherment")
        || !add(NID_ext_key_usage, "serverAuth") || !add(NID_subject_alt_name, ii::core::join_fields(names, ','))
        || !X509_sign(cert.get(), key.get(), EVP_sha256())) return {};
    std::unique_ptr<BIO, decltype(&BIO_free)> certPem(BIO_new(BIO_s_mem()), BIO_free), keyPem(BIO_new(BIO_s_mem()), BIO_free);
    if (!certPem || !keyPem || !PEM_write_bio_X509(certPem.get(), cert.get())
        || !PEM_write_bio_PrivateKey(keyPem.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr)) return {};
    const auto bytes = [](BIO *bio) { char *data = nullptr; const auto size = BIO_get_mem_data(bio, &data); return std::string(data, size); };
    TlsConfiguration tls;
    tls.policy.identity.certificate_chain_pem = bytes(certPem.get());
    auto pem = bytes(keyPem.get()); tls.policy.identity.private_key_pem = pem; std::fill(pem.begin(), pem.end(), '\0');
    return tls;
}
}
