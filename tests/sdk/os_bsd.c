#include <os/bsd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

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
    puts("SDK OS BSD passed");
    return 0;
}
