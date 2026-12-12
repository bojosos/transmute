"""Compare Objective-C declarations in local headers and GitHub source archives.

This is a lexical inventory. It cannot establish selector coverage, availability
for a particular deployment target, binary compatibility or runtime behavior.
"""
import argparse
from pathlib import Path
import re
import tarfile


def classes(headers):
    names = set()
    for data in headers:
        src = re.sub(rb"/\*.*?\*/|//[^\n]*", b"", data, flags=re.S)
        # GNUstep uses this macro instead of lightweight generics in many headers.
        src = re.sub(rb"GS_GENERIC_CLASS\(\s*(NS\w+)[^)]*\)", rb"\1", src)
        for match in re.finditer(rb"@interface\s+(NS\w+)\b\s*(?:<[^;{}]*?>\s*)?", src):
            name = match[1].decode("ascii")
            suffix = src[match.end():match.end() + 1]
            if suffix == b":" or (name in {"NSObject", "NSProxy"} and suffix == b"{"):
                names.add(name)
    if not names:
        raise ValueError("No Objective-C classes found. Check the header or archive layout.")
    return names


def archive(path, directory):
    # Read regular header files directly. Never unpack or execute upstream code.
    with tarfile.open(path, "r:gz") as source:
        return classes(source.extractfile(item).read() for item in source
                       if item.isfile() and item.name.endswith(".h")
                       and item.name.partition("/")[2].startswith(directory + "/"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archives", type=Path, help="directory with libs-gui.tgz, libs-base.tgz and darling-cocotron.tgz")
    parser.add_argument("--include", type=Path, default=Path(__file__).resolve().parents[2] / "runtime/include")
    parser.add_argument("--missing", action="store_true", help="show names absent from the local headers")
    args = parser.parse_args()
    for framework, repo in (("Foundation", "libs-base"), ("AppKit", "libs-gui")):
        headers = list((args.include / framework).rglob("*.h"))
        if framework == "Foundation":
            # Alchemy's Foundation/NSObject.h includes the Objective-C root class.
            headers.append(args.include / "objc/NSObject.h")
        local = classes(path.read_bytes() for path in headers)
        gnu = archive(args.archives / f"{repo}.tgz", f"Headers/{framework}")
        references = {"GNUstep": gnu}
        if framework == "AppKit":
            cocotron = archive(args.archives / "darling-cocotron.tgz", "AppKit/include/AppKit")
            references.update({"Darling Cocotron": cocotron, "common to both": gnu & cocotron})
        print(f"{framework} Alchemy declares {len(local)} classes")
        for name, reference in references.items():
            print(f"  {name} overlap {len(local & reference)}/{len(reference)}")
            if args.missing:
                print("    " + " ".join(sorted(reference - local)))


if __name__ == "__main__":
    main()
