#ifndef ALCHEMY_MACH_O_LOADER_H
#define ALCHEMY_MACH_O_LOADER_H

/* Mach-O records used by dyld image callbacks and LP64 image inspection.
   Load command offsets and string references are relative to the file or
   containing command, even when the image is mapped into a 64-bit task. */
#include <stdint.h>

#define MH_MAGIC       0xfeedfaceU
#define MH_MAGIC_64    0xfeedfacfU
#define MH_CIGAM       0xcefaedfeU
#define MH_CIGAM_64    0xcffaedfeU
#define MH_OBJECT      0x1U
#define MH_EXECUTE     0x2U
#define MH_DYLIB       0x6U
#define MH_BUNDLE      0x8U
#define MH_PIE         0x200000U

struct mach_header {
    uint32_t magic;
    int32_t cputype, cpusubtype;
    uint32_t filetype, ncmds, sizeofcmds, flags;
};
struct mach_header_64 {
    uint32_t magic;
    int32_t cputype, cpusubtype;
    uint32_t filetype, ncmds, sizeofcmds, flags, reserved;
};

#define LC_REQ_DYLD      0x80000000U
#define LC_SYMTAB        0x2U
#define LC_LOAD_DYLIB    0xcU
#define LC_ID_DYLIB      0xdU
#define LC_SEGMENT_64    0x19U
#define LC_UUID          0x1bU
#define LC_MAIN          (0x28U | LC_REQ_DYLD)
#define LC_BUILD_VERSION 0x32U
#define SEG_TEXT  "__TEXT"
#define SEG_DATA  "__DATA"
#define SECT_TEXT "__text"
#define SECT_DATA "__data"

struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 {
    uint32_t cmd, cmdsize;
    char segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    int32_t maxprot, initprot;
    uint32_t nsects, flags;
};
struct section_64 {
    char sectname[16], segname[16];
    uint64_t addr, size;
    uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
struct symtab_command { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
union lc_str { uint32_t offset; };
struct dylib {
    union lc_str name;
    uint32_t timestamp, current_version, compatibility_version;
};
struct dylib_command { uint32_t cmd, cmdsize; struct dylib dylib; };
struct uuid_command { uint32_t cmd, cmdsize; uint8_t uuid[16]; };
struct build_version_command { uint32_t cmd, cmdsize, platform, minos, sdk, ntools; };
struct build_tool_version { uint32_t tool, version; };
struct entry_point_command { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; };

#endif
