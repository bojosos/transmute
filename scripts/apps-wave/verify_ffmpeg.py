"""Verify lossless macOS FFmpeg and ffprobe workflows under Alchemy."""
import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile


def verify(engine, runtimes, ffmpeg, ffprobe, work, load_base):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("ALCHEMY_", "AV_LOG_", "FFREPORT"))}
    env.update(HOME=str(work), USERPROFILE=str(work), TMPDIR=str(work), TMP=str(work), TEMP=str(work),
               ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1", ALCHEMY_GUI_NO_CRASH_DIALOG="1",
               ALCHEMY_NETWORK="loopback")
    command = [engine, "--no-auto-runtime"]
    for path in runtimes:
        command.extend(["--runtime-dir", path])
    if load_base:
        command.extend(["--load-base", load_base])

    def run(tool, *args, data=b"", expected=0):
        opts = ["-hide_banner", "-v", "error", "-threads", "1"]
        if tool == ffmpeg:
            opts += ["-nostdin", "-nostats", "-filter_threads", "1", "-filter_complex_threads", "1"]
        result = subprocess.run([*command, tool, *opts, *args], input=data, capture_output=True,
                                cwd=work, env=env, timeout=90,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if result.returncode != expected:
            raise RuntimeError(f"{tool.name} {args} exited {result.returncode}, expected {expected}\n"
                               + result.stderr[:2000].decode(errors="replace"))
        return result.stdout, result.stderr

    # Two distinct frames and one second of stereo samples, including both
    # signed limits. Binary pipes must also preserve NUL, CR, LF and 0x1a.
    frames = bytes((i * 43 + i // 7) % 256 for i in range(2 * (16 * 16 + 2 * 8 * 8)))
    pcm = b"".join(struct.pack("<hh", i * 131 % 65536 - 32768, 32767 - i * 53 % 65536)
                   for i in range(8000))
    audio = work / "stereo input.pcm"
    audio.write_bytes(pcm)
    movie = work / "two frames.mkv"
    run(ffmpeg, "-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", "16x16",
        "-framerate", "2", "-i", "pipe:0", "-f", "s16le", "-ar", "8000", "-ac", "2",
        "-i", audio.name, "-map", "0:v:0", "-map", "1:a:0", "-c:v", "ffv1", "-c:a", "flac",
        "-threads", "1", movie.name, data=frames)
    encoded = movie.read_bytes()
    if not encoded.startswith(b"\x1a\x45\xdf\xa3"):
        raise RuntimeError("Missing Matroska header")
    metadata, _ = run(ffprobe, "-count_frames", "-show_entries",
                      "stream=codec_name,width,height,pix_fmt,nb_read_frames,sample_rate,channels",
                      "-of", "json", movie.name)
    streams = json.loads(metadata)["streams"]
    if (len(streams) != 2 or streams[0].get("codec_name") != "ffv1"
            or streams[0].get("pix_fmt") != "yuv420p" or streams[0].get("nb_read_frames") != "2"
            or (streams[0].get("width"), streams[0].get("height")) != (16, 16)
            or streams[1].get("codec_name") != "flac" or streams[1].get("sample_rate") != "8000"
            or streams[1].get("channels") != 2):
        raise RuntimeError(f"Incorrect stream metadata {streams!r}")
    video, _ = run(ffmpeg, "-i", movie.name, "-map", "0:v:0", "-threads", "1",
                   "-pix_fmt", "yuv420p", "-f", "rawvideo", "pipe:1")
    sound, _ = run(ffmpeg, "-i", movie.name, "-map", "0:a:0", "-threads", "1", "-f", "s16le", "pipe:1")
    if video != frames or sound != pcm:
        raise RuntimeError(f"Lossless decode mismatch ({len(video)} video bytes and {len(sound)} audio bytes)")
    print("FFV1, FLAC, Matroska stream metadata and exact decoded bytes passed")

    _, error = run(ffprobe, "-i", "pipe:0", data=b"not a media file\n", expected=1)
    if b"Invalid data" not in error or movie.read_bytes() != encoded or audio.read_bytes() != pcm:
        raise RuntimeError("Bad media did not produce the expected diagnostic or changed a file")
    print("Invalid input and file preservation passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alchemy", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, action="append", default=[])
    parser.add_argument("--ffmpeg", type=Path, required=True)
    parser.add_argument("--ffprobe", type=Path, required=True)
    parser.add_argument("--load-base")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="Alchemy Media ") as directory:
        verify(args.alchemy.resolve(strict=True), [path.resolve(strict=True) for path in args.runtime],
               args.ffmpeg.resolve(strict=True), args.ffprobe.resolve(strict=True),
               Path(directory).resolve(), args.load_base)


if __name__ == "__main__":
    main()
