#include <os/bsd.h>
#include <os/assumes.h>
#include <os/boot_mode_private.h>
#include <os/variant_private.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/csr.h>
#include <xpc/private.h>

static int inspect_xpc_plist(void) {
    char xml[] = "<plist version=\"1.0\"><dict><key>active</key><true/>"
                 "<key>items</key><array><string>guest</string><integer>-3</integer></array>"
                 "<key>when</key><date>2001-01-01T00:00:00Z</date></dict></plist>";
    xpc_object_t root = xpc_create_from_plist(xml, sizeof xml - 1);
    if (!root || xpc_get_type(root) != XPC_TYPE_DICTIONARY || xpc_dictionary_get_count(root) != 3 ||
        !xpc_dictionary_get_bool(root, "active") || xpc_dictionary_get_bool(root, "items") ||
        xpc_dictionary_get_date(root, "when") != INT64_C(978307200000000000)) return 20;
    xpc_object_t items = xpc_dictionary_get_array(root, "items");
    if (!items || xpc_get_type(items) != XPC_TYPE_ARRAY || xpc_retain(items) != items) return 21;
    xpc_release(root);
    memset(xml, 0, sizeof xml);
    const char *name = xpc_array_get_string(items, 0);
    if (xpc_array_get_count(items) != 2 || !name || strcmp(name, "guest") ||
        xpc_array_get_int64(items, 1) != -3) return 22;
    xpc_release(items);
    static const char truncated[] = "<plist><dict/>";
    static const char surplus[] = "<plist><dict/></plist><dict/>";
    if (xpc_create_from_plist(truncated, sizeof truncated - 1) ||
        xpc_create_from_plist(surplus, sizeof surplus - 1) || xpc_create_from_plist(NULL, 0)) return 23;
    return 0;
}

static int inspect_variants(void) {
    csr_config_t config = UINT32_MAX;
    if (csr_get_active_config(&config) || config || csr_check(0) ||
        csr_check(CSR_ALLOW_APPLE_INTERNAL) != -1 || errno != EPERM) return 30;
    int evaluations = 0;
    os_assert(++evaluations == 1);
    char *message = _os_assert_log(123);
    if (evaluations != 1 || !message || !strstr(message, "123")) return 31;
    free(message);
    const char *caller = "org.transmute.guest";
    const char *boot = "unchanged";
    uint64_t status = 0, replacement = 0;
    size_t size = sizeof status;
    if (sysctlbyname("kern.osvariant_status", &status, &size, NULL, 0) || size != sizeof status ||
        (status & UINT64_C(0x70000000f0000000)) != UINT64_C(0x70000000f0000000) ||
        ((status >> 48) & 15) != 1 || !os_boot_mode_query(&boot) || boot) return 12;
    if (sysctlbyname("kern.osvariant_status", NULL, NULL, &replacement, sizeof replacement) != -1 ||
        errno != EPERM) return 13;
    void *copy = NULL;
    if (sysctlbyname_get_data_np("kern.osvariant_status", &copy, &size) || size != sizeof status ||
        !copy || memcmp(copy, &status, size)) return 14;
    free(copy);
    uint32_t ephemeral = 1;
    size = sizeof ephemeral;
    if (sysctlbyname("hw.ephemeral_storage", &ephemeral, &size, NULL, 0) || size != sizeof ephemeral ||
        ephemeral || os_variant_uses_ephemeral_storage(caller)) return 15;
    if (os_variant_has_internal_content(caller) || os_variant_has_internal_ui(caller) ||
        os_variant_has_factory_content(caller) || os_variant_allows_internal_security_policies(caller) ||
        os_variant_allows_security_research(caller) || os_variant_is_darwinos(caller) ||
        os_variant_is_basesystem(caller) || os_variant_is_recovery(caller)) return 16;
    const bool diagnostics = ((status >> 6) & 3) == 3 && !((status >> 33) & 1);
    if (os_variant_has_internal_diagnostics(caller) != diagnostics ||
        os_variant_check(NULL, "HasInternalDiagnostics") != diagnostics ||
        !os_variant_check(caller, "hasfulllogging") || os_variant_check(caller, "HasFull") ||
        os_variant_check(caller, "UnknownVariant")) return 17;
    char *a = os_variant_copy_description(NULL), *b = os_variant_copy_description(caller);
    const char *expected = diagnostics ? "HasFullLogging HasInternalDiagnostics" : "HasFullLogging";
    if (!a || !b || a == b || strcmp(a, expected) || strcmp(b, expected)) return 18;
    a[0] = 0;
    free(a);
    if (strcmp(b, expected)) return 19;
    free(b);
    return 0;
}

static bool inspect(void *context, const char *name, const char *value, bool flag) {
    unsigned *step = context;
    int64_t number;
    switch (++*step) {
    case 1:
        if (!flag && !strcmp(name, "count") && value && os_boot_arg_string_to_int(value, &number) && number == 12)
            return true;
        break;
    case 2:
        if (flag && !strcmp(name, "-flag") && !value) return true;
        break;
    case 3:
        if (!flag && !strcmp(name, "plain") && value && !strcmp(value, "1")) return false;
        break;
    }
    *step = 100;
    return false;
}

int main(void) {
    const char *line = "count=014\t-flag plain extra=a=b count=42 -whole=token";
    int64_t number = 23;
    if (os_parse_boot_arg_from_buffer_int(line, "cou", &number) || number != 23 ||
        os_parse_boot_arg_from_buffer_int(line, "extra", &number) || number != 23 ||
        !os_parse_boot_arg_from_buffer_int(line, "extra", NULL)) return 1;
    if (!os_parse_boot_arg_from_buffer_int(line, "count", &number) || number != 12 ||
        !os_parse_boot_arg_from_buffer_int(line, "-flag", &number) || number != 1 ||
        !os_parse_boot_arg_from_buffer_int(line, "plain", &number) || number != 1) return 2;
    if (!os_boot_arg_string_to_int("-0x100000001", &number) || number != -INT64_C(4294967297) ||
        os_boot_arg_string_to_int("99tail", &number) || number != -INT64_C(4294967297)) return 3;
    char text[8] = "safe";
    if (os_parse_boot_arg_from_buffer_string(line, "-whole", text, sizeof text) ||
        !os_parse_boot_arg_from_buffer_string(line, "extra", text, 0) || strcmp(text, "safe") ||
        !os_parse_boot_arg_from_buffer_string(line, "extra", text, 3) || strcmp(text, "a=") || text[3] != 'e') return 4;
    if (!os_parse_boot_arg_from_buffer_string(line, "-whole=token", text, sizeof text) || *text ||
        !os_parse_boot_arg_from_buffer_string(line, "plain", text, sizeof text) || strcmp(text, "1")) return 5;

    unsigned calls = 0, *count = &calls;
    os_enumerate_boot_args_from_buffer(line, count, inspect);
    if (calls != 3) return 6;
    calls = 0;
    os_enumerate_boot_args_from_buffer_b(line, ^bool(const char *key, const char *value, bool flag) {
        return inspect(count, key, value, flag);
    });
    if (calls != 3 || !os_parse_boot_arg_from_buffer_string(line, "extra", text, sizeof text) ||
        strcmp(text, "a=b")) return 7;

    int mib[] = {CTL_KERN, KERN_OSTYPE};
    void *first = NULL, *second = NULL;
    size_t n = 0, m = 0;
    if (sysctl_get_data_np(mib, 2, &first, &n) || sysctlbyname_get_data_np("kern.ostype", &second, &m) ||
        !first || !second || first == second || n != m || !n || ((char *)first)[n - 1] || memcmp(first, second, n)) return 8;
    free(first);
    free(second);
    first = text;
    n = 123;
    if (sysctlbyname_get_data_np("kern.alchemy_nonexistent_key", &first, &n) != ENOENT ||
        sysctl_get_data_np(mib, 1, &first, &n) != EINVAL || first != text || n != 123) return 9;
    // A guest without live boot arguments must not expose the host's options.
    if (sysctlbyname("kern.bootargs", NULL, &n, NULL, 0) == -1) {
        number = 123;
        if (os_parse_boot_arg_int("debug", &number) || number != 123 ||
            os_parse_boot_arg_string("debug", text, sizeof text) || strcmp(text, "a=b")) return 10;
        calls = 0;
        os_enumerate_boot_args(count, inspect);
        os_enumerate_boot_args_b(^bool(const char *key, const char *value, bool flag) {
            return inspect(count, key, value, flag);
        });
        if (calls) return 11;
    }
    int variants = inspect_variants();
    if (variants) return variants;
    int plist = inspect_xpc_plist();
    if (plist) return plist;
    puts("SDK OS BSD passed");
    return 0;
}
