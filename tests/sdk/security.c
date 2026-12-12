#include <Security/Security.h>
#include <stdio.h>

int main(void) {
    unsigned char bytes[34] = {0};
    bytes[0] = 45;
    bytes[33] = 67;
    if (SecRandomCopyBytes(kSecRandomDefault, 32, bytes + 1) != errSecSuccess ||
        bytes[0] != 45 || bytes[33] != 67) return 1;
    const unsigned char invalid[] = {0x30, 0x00};
    CFDataRef der = CFDataCreate(kCFAllocatorDefault, invalid, sizeof invalid);
    if (!der || !SecCertificateGetTypeID() || SecCertificateCreateWithData(NULL, der)) return 2;
    CFRelease(der);
    SecPolicyRef ssl = SecPolicyCreateSSL(1, CFSTR("test.invalid"));
    if (!ssl || CFGetTypeID(ssl) != SecPolicyGetTypeID()) return 3;
    CFDictionaryRef properties = SecPolicyCopyProperties(ssl);
    CFRelease(ssl);
    if (!properties ||
        !CFEqual(CFDictionaryGetValue(properties, kSecPolicyOid), kSecPolicyAppleSSL) ||
        !CFEqual(CFDictionaryGetValue(properties, kSecPolicyName), CFSTR("test.invalid"))) return 4;
    SecPolicyRef restored = SecPolicyCreateWithProperties(kSecPolicyAppleSSL, properties);
    CFRelease(properties);
    if (!restored) return 5;
    properties = SecPolicyCopyProperties(restored);
    CFRelease(restored);
    if (!properties || !CFEqual(CFDictionaryGetValue(properties, kSecPolicyName), CFSTR("test.invalid"))) return 6;
    CFRelease(properties);
    if (SecPolicyCreateWithProperties(CFSTR("unknown-policy"), NULL)) return 7;
    CFStringRef message = SecCopyErrorMessageString(errSecParam, NULL);
    if (!message || !CFStringGetLength(message)) return 8;
    CFRelease(message);
    puts("SDK Security passed");
    return 0;
}
