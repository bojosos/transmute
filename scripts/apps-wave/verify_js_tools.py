"""Verify unmodified macOS esbuild and Biome CLIs in disposable projects."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import quote


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def verify_esbuild(work, run):
    sources = {
        "caf\u00e9.ts": "export const answer: number = 42;\n",
        "index.ts": 'import { answer } from "./caf\u00e9"; console.log(answer);\n',
    }
    for name, text in sources.items():
        (work / name).write_bytes(text.encode())
    run("index.ts", "--bundle", "--format=esm", "--minify-whitespace", "--log-level=error",
        "--outfile=dist/bundle.js", "--metafile=meta.json", "--sourcemap=external")
    output = work / "dist/bundle.js"
    expected = b"var answer=42;console.log(answer);\n"
    check(output.read_bytes() == expected, "Unexpected minified bundle")
    metadata = json.loads((work / "meta.json").read_bytes())
    check(set(metadata["inputs"]) == set(sources), "Incorrect dependency graph")
    bundle = metadata["outputs"]["dist/bundle.js"]
    check(bundle["bytes"] == len(expected) and bundle["entryPoint"] == "index.ts", "Wrong output metadata")
    mapping = json.loads((work / "dist/bundle.js.map").read_bytes())
    check(mapping["version"] == 3 and mapping["mappings"], "Empty or invalid source map")
    # esbuild's metadata uses paths and its source maps use relative URLs.
    check(mapping["sources"] == ["../" + quote(name) for name in sources] and
          mapping["sourcesContent"] == list(sources.values()), "Source map lost source names or contents")
    (work / "bad.ts").write_bytes(b'import "./missing";\n')
    diagnostic = run("bad.ts", "--bundle", "--log-level=error", "--outfile=bad.js", expected=1)
    check(b"missing" in diagnostic and not (work / "bad.js").exists(), "Missing import was not rejected cleanly")
    check(output.read_bytes() == expected, "Failed compilation changed an unrelated bundle")
    print("esbuild bundle, dependency graph, source map and missing import passed")


def verify_biome(work, run):
    source = work / "Nested Sources" / "sample.js"
    source.parent.mkdir()
    before = b"const answer={a:42,b:true}\n"
    after = b"const answer = { a: 42, b: true }\n"
    source.write_bytes(before)
    (work / "biome.json").write_bytes(b'{"javascript":{"formatter":{"semicolons":"asNeeded"}}}\n')
    filename = source.relative_to(work).as_posix()
    report = run("format", filename, expected=1)
    check(b"sample.js" in report and source.read_bytes() == before, "Format check failed to preserve input")
    run("format", "--write", filename)
    check(source.read_bytes() == after, "Incorrect Biome output or configuration discovery")
    run("format", filename)
    check(source.read_bytes() == after, "Clean format check changed the file")
    print("Biome config discovery, check, write and clean check passed")


def verify(engine, runtimes, tool, case):
    command = [engine, "--no-auto-runtime"]
    for directory in runtimes:
        command.extend(["--runtime-dir", directory])
    command.append(tool)
    with tempfile.TemporaryDirectory(prefix="alchemy JS ") as directory:
        work = Path(directory).resolve()
        env = dict(os.environ, HOME=directory, USERPROFILE=directory, TMPDIR=directory,
                   TEMP=directory, TMP=directory, NO_COLOR="1", ALCHEMY_NETWORK="loopback",
                   ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1", ALCHEMY_GUI_NO_CRASH_DIALOG="1")
        for key in ("ALCHEMY_PROBE_MISSING", "ALCHEMY_RUNTIME_DIR", "BIOME_CONFIG_PATH"):
            env.pop(key, None)

        def run(*args, expected=0):
            result = subprocess.run([*command, *args], cwd=work, env=env, stdin=subprocess.DEVNULL,
                                    capture_output=True, timeout=90,
                                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            log = result.stdout + result.stderr
            if result.returncode != expected:
                raise RuntimeError(f"{tool.name} {args} returned {result.returncode}, expected {expected}\n"
                                   + log[:2000].decode(errors="replace"))
            return log

        print(tool.name, run("--version").decode(errors="replace").strip())
        case(work, run)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alchemy", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, action="append", default=[])
    parser.add_argument("--esbuild", type=Path)
    parser.add_argument("--biome", type=Path)
    args = parser.parse_args()
    if not (args.esbuild or args.biome):
        parser.error("supply --esbuild or --biome or both")
    engine = args.alchemy.resolve(strict=True)
    runtimes = [path.resolve(strict=True) for path in args.runtime]
    for tool, case in ((args.esbuild, verify_esbuild), (args.biome, verify_biome)):
        if tool:
            verify(engine, runtimes, tool.resolve(strict=True), case)


if __name__ == "__main__":
    main()
