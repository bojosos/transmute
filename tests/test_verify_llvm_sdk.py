"""Check the evidence required by the macOS LLVM guest verification."""
import json
from pathlib import Path, PurePosixPath, PureWindowsPath
import struct
import sys
import tempfile
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/apps-wave"))
import verify_llvm_sdk as proof


class VerifyLLVMSDKTests(unittest.TestCase):
    def test_guest_paths_preserve_spaces_and_drives(self):
        self.assertEqual(proof.guest_path(PureWindowsPath("d:/build space/usr")), "/Volumes/D/build space/usr")
        self.assertEqual(proof.guest_path(PurePosixPath("/opt/Alchemy SDK")), "/opt/Alchemy SDK")

    def test_manifest_matches_entire_tree(self):
        with tempfile.TemporaryDirectory() as directory:
            sdk = Path(directory)
            name = "usr/lib/libSystem.tbd"
            library = sdk / name
            library.parent.mkdir(parents=True)
            library.write_bytes(b"stub")
            manifest = {"target": proof.TARGET, "runtime": "Alchemy", "sha256": {name: proof.digest(b"stub")}}
            (sdk / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
            proof.check_sdk(sdk)
            (sdk / "unexpected.h").touch()
            with self.assertRaises(ValueError):
                proof.check_sdk(sdk)
            (sdk / "unexpected.h").unlink()
            library.write_bytes(b"different")
            with self.assertRaises(ValueError):
                proof.check_sdk(sdk)
            library.unlink()
            with self.assertRaises(ValueError):
                proof.check_sdk(sdk)

    def test_macho_kind_and_architecture(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "output"
            path.write_bytes(struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 1, 0, 0, 0, 0))
            proof.check_image(path, proof.MH_OBJECT)
            with self.assertRaises(ValueError):
                proof.check_image(path, proof.MH_EXECUTE)
            path.write_bytes(struct.pack("<8I", 0xfeedfacf, 0x01000007, 3, 2, 0, 0, 0, 0))
            with self.assertRaises(ValueError):
                proof.check_image(path, proof.MH_EXECUTE)
            path.write_bytes(b"")
            with self.assertRaises(ValueError):
                proof.check_image(path, proof.MH_OBJECT)

    def test_linker_must_be_the_spawned_program(self):
        linker = "/Volumes/C/LLVM 23/bin/ld64.lld"
        prefix = b"[alchemy process] child 1001 of 1000: /Volumes/C/LLVM 23/bin/"
        trace = prefix + b"clang 'clang' '--ld-path=" + linker.encode() + b"'\n"
        with self.assertRaises(ValueError):
            proof.check_linker(trace, linker)
        trace += prefix + b"ld64.lld 'ld64.lld' '-o' 'guest'\n"
        proof.check_linker(trace, linker)
        with self.assertRaises(ValueError):
            proof.check_linker(trace, "/other/bin/ld64.lld")

    def test_driver_used_the_requested_sdk(self):
        sdk = "/Volumes/C/SDK with spaces"
        headers = (f". {sdk}/usr/include/AppKit/AppKit.h\n"
                   f".. {sdk}/usr/include/AppKit/../Foundation/Foundation.h\n")
        stubs = "".join(f"{sdk}/System/Library/Frameworks/{name}.framework/{name}.tbd"
                        f"(/System/Library/Frameworks/{name}.framework/Versions/C/{name})\n"
                        for name in ("AppKit", "Foundation"))
        proof.check_cocoa_inputs(sdk, headers + stubs)
        with self.assertRaisesRegex(ValueError, "AppKit.h"):
            proof.check_cocoa_inputs(sdk, headers.replace(sdk, "/other", 1) + stubs)
        with self.assertRaisesRegex(ValueError, "AppKit.tbd"):
            proof.check_cocoa_inputs(sdk, headers + stubs.replace(sdk, "/other", 1))


if __name__ == "__main__":
    unittest.main()
