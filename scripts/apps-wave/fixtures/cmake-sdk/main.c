#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>

int answer(void);

int main(int argc, char **argv) {
    struct utsname host;
    int arm64;
    size_t size = sizeof arm64;
    if (uname(&host) || strcmp(host.machine, GUEST_CPU) ||
        sysctlbyname("hw.optional.arm64", &arm64, &size, NULL, 0) || size != sizeof arm64 || arm64 != 1)
        return 1;
    char name[512];
    if (snprintf(name, sizeof name, "%s-%s", host.sysname, host.release) < 0 ||
        strcmp(name, GUEST_SYSTEM)) return 2;
    if (argc != 2 || strcmp(argv[1], "two words")) return 3;
    printf("%s %s %d\n", name, host.machine, answer());
    return 0;
}
