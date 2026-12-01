#!/usr/bin/env python3
"""Compare read-only/text/data footprints of identical hot-path ARM translation units."""
import json
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
SIZE = ROOT / ".cache/arm-webos-linux-gnueabi_sdk-buildroot/bin/arm-webos-linux-gnueabi-size"


def main():
    commands = json.loads(subprocess.check_output(["ninja", "-t", "compdb"], cwd=BUILD))
    print("source\toptimization\ttext_and_rodata_bytes\tdata_bytes\tbss_bytes")
    with tempfile.TemporaryDirectory(dir=BUILD) as scratch:
        for name in ("audio.cpp", "receiver_ingress.cpp", "direct_bufferstream.cpp"):
            entry, = [item for item in commands if Path(item["file"]).name == name]
            argv = shlex.split(entry["command"])
            # Retain exactly the SDK, preprocessor and include flags used for the shipped binary.
            # Put scratch outputs and dependencies outside the actual Ninja object paths.
            obj = str(Path(scratch) / (name + ".o"))
            argv[argv.index("-o") + 1] = obj
            for flag, value in (("-MF", obj + ".d"), ("-MT", obj)):
                if flag in argv:
                    argv[argv.index(flag) + 1] = value
            for level in ("-O2", "-Os"):
                subprocess.run([*argv, level], cwd=entry["directory"], check=True)
                sizes = subprocess.check_output([SIZE, obj], text=True).splitlines()[-1].split()
                print("\t".join([name, level, *sizes[:3]]))


if __name__ == "__main__":
    main()
