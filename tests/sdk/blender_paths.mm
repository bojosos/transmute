// Link this driver with Blender's unmodified GHOST_SystemPathsCocoa.mm.
// Only query paths. Adding a recent file would affect the host desktop.
#include "GHOST_SystemPathsCocoa.hh"
#include <stdio.h>
#include <string.h>

int main() {
    GHOST_SystemPathsCocoa paths;
    const char *user = paths.getUserDir(405, "4.5");
    const char *system = paths.getSystemDir(405, "4.5");
    if (!user || !strstr(user, "/Library/Application Support/Blender/4.5")) return 1;
    if (!system || strcmp(system, "/Library/Application Support/Blender/4.5")) return 2;
    const char *downloads = paths.getUserSpecialDir(GHOST_kUserSpecialDirDownloads);
    if (!downloads || !strstr(downloads, "/Downloads")) return 3;
    const char *binary = paths.getBinaryDir();
    if (!binary || !*binary) return 4;
    puts("SDK Blender paths passed");
    return 0;
}
