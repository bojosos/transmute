#include <CommonCrypto/CommonCrypto.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(CC_MD5_CTX) == 92 && sizeof(CC_SHA1_CTX) == 96, "Darwin digest ABI");
_Static_assert(sizeof(CC_SHA256_CTX) == 104 && sizeof(CC_SHA512_CTX) == 208, "Darwin SHA-2 ABI");
_Static_assert(sizeof(CCHmacContext) == 384 && _Alignof(CCHmacContext) == 4, "Darwin HMAC ABI");

int main(void) {
    const unsigned char abc[] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    unsigned char result[CC_SHA512_DIGEST_LENGTH], other[sizeof result];
    CC_SHA256_CTX state;
    if (!CC_SHA256_Init(&state) || !CC_SHA256_Update(&state, "a", 1)) return 1;
    CC_SHA256_CTX copy = state;
    if (!CC_SHA256_Update(&state, "bc", 2) || !CC_SHA256_Final(result, &state) ||
        memcmp(result, abc, sizeof abc)) return 2;
    if (!CC_SHA256_Final(result, &copy) || CC_SHA256("a", 1, other) != other ||
        memcmp(result, other, CC_SHA256_DIGEST_LENGTH)) return 3;
    CCHmacContext mac;
    CCHmacInit(&mac, kCCHmacAlgSHA512, "key", 3);
    CCHmacUpdate(&mac, "a", 1);
    CCHmacUpdate(&mac, "bc", 2);
    CCHmacFinal(&mac, result);
    CCHmac(kCCHmacAlgSHA512, "key", 3, "abc", 3, other);
    if (memcmp(result, other, sizeof result)) return 4;
    if (CCRandomGenerateBytes(result, 16) != kCCSuccess) return 5;

    // AES-128, zero key and zero plaintext. Check both the stack arguments
    // of the one-shot API and retry after a short streaming output buffer.
    const unsigned char zero[16] = {0};
    const unsigned char expected[] = {
        0x66,0xe9,0x4b,0xd4,0xef,0x8a,0x2c,0x3b,0x88,0x4c,0xfa,0x59,0xca,0x34,0x2b,0x2e
    };
    size_t written = 0;
    if (CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, zero, sizeof zero, NULL, zero, sizeof zero,
                result, sizeof result, &written) || written != 16 || memcmp(result, expected, 16)) return 6;
    CCCryptorRef stream = NULL;
    if (CCCryptorCreateWithMode(kCCEncrypt, kCCModeCBC, kCCAlgorithmAES, ccNoPadding, zero,
                                 zero, sizeof zero, NULL, 0, 0, 0, &stream) || !stream) return 7;
    if (CCCryptorGetOutputLength(stream, sizeof zero, false) != 16 ||
        CCCryptorUpdate(stream, zero, 16, result, 15, &written) != kCCBufferTooSmall ||
        CCCryptorUpdate(stream, zero, 16, result, 16, &written) || written != 16 ||
        memcmp(result, expected, 16) || CCCryptorFinal(stream, result + written, 16, &written) ||
        written || CCCryptorRelease(stream)) return 8;

    // A DES IV ends right before an inaccessible page. Neither entry point
    // may read a full AES block here, even on a host without DES support.
    mach_vm_address_t base = 0;
    vm_size_t page = 0;
    mach_port_t task = mach_task_self();
    if (host_page_size(mach_host_self(), &page) ||
        mach_vm_allocate(task, &base, 2 * page, VM_FLAGS_ANYWHERE) ||
        mach_vm_protect(task, base + page, page, FALSE, VM_PROT_NONE)) return 9;
    unsigned char *iv = (unsigned char *)(base + page - kCCBlockSizeDES);
    const unsigned char key[] = {0x13,0x34,0x57,0x79,0x9b,0xbc,0xdf,0xf1};
    memcpy(iv, key, sizeof key);
    CCStatus status = CCCryptorCreate(kCCEncrypt, kCCAlgorithmDES, 0, key, sizeof key, iv, &stream);
    if (status != kCCUnimplemented && (status || CCCryptorRelease(stream))) return 10;
    if (CCCrypt(kCCEncrypt, kCCAlgorithmDES, 0, key, sizeof key, iv, zero, sizeof key,
                result, sizeof result, &written) != status || (!status && written != 8)) return 11;
    if (mach_vm_deallocate(task, base, 2 * page)) return 12;

    // RFC 6070, test 2. A zero millisecond calibration still has a floor.
    const unsigned char derived[] = {
        0xea,0x6c,0x01,0x4d,0xc7,0x2d,0x6f,0x8c,0xcd,0x1e,0xd9,0x2a,0xce,0x1d,0x41,0xf0,0xd8,0xde,0x89,0x57
    };
    if (CCKeyDerivationPBKDF(kCCPBKDF2, "password", 8, (const uint8_t *)"salt", 4,
                             kCCPRFHmacAlgSHA1, 2, result, sizeof derived) ||
        memcmp(result, derived, sizeof derived)) return 13;
    if (CCCalibratePBKDF(kCCPBKDF2, 8, 4, kCCPRFHmacAlgSHA1, sizeof derived, 0) != 10000) return 14;
    puts("SDK CommonCrypto passed");
    return 0;
}
