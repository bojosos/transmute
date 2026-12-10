/* Project-authored (MIT) header declaring curl's x509asn1.c helpers and ASN.1 tags. */
#ifndef ALCHEMY_LIBCURL_VTLS_X509ASN1_H
#define ALCHEMY_LIBCURL_VTLS_X509ASN1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CURL_ASN1_UNIVERSAL             0
#define CURL_ASN1_APPLICATION           1
#define CURL_ASN1_CONTEXT_SPECIFIC      2
#define CURL_ASN1_PRIVATE               3

#define CURL_ASN1_BOOLEAN               1
#define CURL_ASN1_INTEGER               2
#define CURL_ASN1_BIT_STRING            3
#define CURL_ASN1_OCTET_STRING          4
#define CURL_ASN1_NULL                  5
#define CURL_ASN1_OBJECT_IDENTIFIER     6
#define CURL_ASN1_OBJECT_DESCRIPTOR     7
#define CURL_ASN1_INSTANCE_OF           8
#define CURL_ASN1_REAL                  9
#define CURL_ASN1_ENUMERATED            10
#define CURL_ASN1_EMBEDDED              11
#define CURL_ASN1_UTF8_STRING           12
#define CURL_ASN1_RELATIVE_OID          13
#define CURL_ASN1_SEQUENCE              16
#define CURL_ASN1_SET                   17
#define CURL_ASN1_NUMERIC_STRING        18
#define CURL_ASN1_PRINTABLE_STRING      19
#define CURL_ASN1_TELETEX_STRING        20
#define CURL_ASN1_VIDEOTEX_STRING       21
#define CURL_ASN1_IA5_STRING            22
#define CURL_ASN1_UTC_TIME              23
#define CURL_ASN1_GENERALIZED_TIME      24
#define CURL_ASN1_GRAPHIC_STRING        25
#define CURL_ASN1_VISIBLE_STRING        26
#define CURL_ASN1_GENERAL_STRING        27
#define CURL_ASN1_UNIVERSAL_STRING      28
#define CURL_ASN1_CHARACTER_STRING      29
#define CURL_ASN1_BMP_STRING            30

#define CURL_ASN1_MAX_RECURSIONS        16

struct Curl_asn1Element {
    const uint8_t *header;
    const uint8_t *beg;
    const uint8_t *end;
    unsigned char eclass;
    unsigned char tag;
    bool constructed;
};

struct Curl_X509certificate {
    struct Curl_asn1Element certificate;
    struct Curl_asn1Element version;
    struct Curl_asn1Element serialNumber;
    struct Curl_asn1Element signatureAlgorithm;
    struct Curl_asn1Element signature;
    struct Curl_asn1Element issuer;
    struct Curl_asn1Element notBefore;
    struct Curl_asn1Element notAfter;
    struct Curl_asn1Element subject;
    struct Curl_asn1Element subjectPublicKeyInfo;
    struct Curl_asn1Element subjectPublicKeyAlgorithm;
    struct Curl_asn1Element subjectPublicKey;
    struct Curl_asn1Element issuerUniqueID;
    struct Curl_asn1Element subjectUniqueID;
    struct Curl_asn1Element extensions;
};

int Curl_parseX509(struct Curl_X509certificate *cert, const uint8_t *beg, const uint8_t *end);
CURLcode Curl_extract_certinfo(struct Curl_easy *data, int certnum, const uint8_t *beg, const uint8_t *end);

#endif /* ALCHEMY_LIBCURL_VTLS_X509ASN1_H */
