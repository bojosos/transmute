"""Verify an unpacked macOS ARM64 Node distribution and its bundled npm offline."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile


def guest_path(path):
    name = path.as_posix()
    return "/Volumes/" + name[0].upper() + name[2:] if name[1:3] == ":/" else name


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def verify(engine, runtimes, node, directory):
    npm = node.parent.parent / "lib/node_modules/npm/bin/npm-cli.js"
    check(npm.is_file(), f"Missing bundled npm at {npm}")
    work, home, tmp = (directory / name for name in ("Example Package", "home", "tmp"))
    for folder in (work, home, tmp):
        folder.mkdir()
    env = {k: v for k, v in os.environ.items()
           if not k.upper().startswith(("ALCHEMY_", "NODE_", "NPM_", "COREPACK_"))}
    env.update(HOME=str(home), USERPROFILE=str(home), TMPDIR=str(tmp), TMP=str(tmp), TEMP=str(tmp),
               NO_COLOR="1", UV_THREADPOOL_SIZE="1", npm_config_offline="true", npm_config_audit="false",
               npm_config_fund="false", npm_config_update_notifier="false", npm_config_ignore_scripts="true",
               npm_config_cache=guest_path(home / ".npm"), npm_config_userconfig=guest_path(home / ".npmrc"),
               npm_config_logs_max="0", ALCHEMY_NETWORK="loopback", ALCHEMY_GUI_CLOAK="1",
               ALCHEMY_GUI_NO_ACTIVATE="1", ALCHEMY_GUI_NO_CRASH_DIALOG="1")
    command = [engine, "--no-auto-runtime"]
    for runtime in runtimes:
        command.extend(["--runtime-dir", runtime])
    command.extend([node, "--v8-pool-size=1"])

    def run(*args, expected=0):
        result = subprocess.run([*command, *args], cwd=work, env=env, stdin=subprocess.DEVNULL,
                                capture_output=True, timeout=120,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0) |
                                getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
        if result.returncode != expected:
            log = (result.stdout + result.stderr)[:2000].decode(errors="replace")
            raise RuntimeError(f"Node {args} returned {result.returncode}, expected {expected}\n{log}")
        return result.stdout.strip()

    manifest = {"name": "@alchemy/offline-example", "version": "1.0.2",
                "exports": {".": "./index.cjs"}, "files": ["index.cjs"]}
    sources = {"package.json": json.dumps(manifest).encode() + b"\n",
               "index.cjs": b"module.exports = n => n + 7;\n"}
    for name, data in sources.items():
        (work / name).write_bytes(data)
    fixture = Path(__file__).with_name("fixtures") / "node_compat.cjs"
    (work / fixture.name).write_bytes(fixture.read_bytes())
    check(run(fixture.name) == b"Node compatibility checks passed", "Incomplete guest checks")
    print("Node child processes, IPC, worker transfers, files and package exports passed")

    pack = (guest_path(npm), "pack", "--offline", "--ignore-scripts", "--json")
    report, = json.loads(run(*pack))
    archive = work / "alchemy-offline-example-1.0.2.tgz"
    packed = archive.read_bytes()
    integrity = "sha512-" + base64.b64encode(hashlib.sha512(packed).digest()).decode()
    check(report["filename"] == archive.name and report["size"] == len(packed)
          and report["integrity"] == integrity, "npm archive metadata or integrity mismatch")
    with tarfile.open(archive, "r:gz") as bundle:
        check(sorted(bundle.getnames()) == sorted("package/" + name for name in sources),
              "Unexpected npm archive contents")
        for name, data in sources.items():
            member = bundle.getmember("package/" + name)
            check(member.isfile() and bundle.extractfile(member).read() == data, f"Bad packed file: {name}")
    (work / "package.json").write_bytes(b'{"name":')
    failure = json.loads(run(*pack, expected=1))
    check(failure["error"]["code"] == "EJSONPARSE" and archive.read_bytes() == packed,
          "npm failed to reject malformed input or changed the existing archive")
    print("Offline npm pack, archive integrity and malformed manifest handling passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alchemy", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, action="append", default=[])
    parser.add_argument("--node", type=Path, required=True, help="macOS ARM64 distribution's bin/node")
    args = parser.parse_args()
    runtimes = [path.resolve(strict=True) for path in args.runtime]
    with tempfile.TemporaryDirectory(prefix="alchemy Node ") as directory:
        verify(args.alchemy.resolve(strict=True), runtimes, args.node.resolve(strict=True), Path(directory).resolve())


if __name__ == "__main__":
    main()
