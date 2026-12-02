#!/usr/bin/env python3
"""Build the local Uke SSC payload object from pinned OEM images."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


HEADER = struct.Struct("<8sII")
ENTRY = struct.Struct("<104sII")
MAGIC = b"UKESSC01"
BUNDLE = "uke-ssc-oem.bin"


def write_bundle(path, root, expected_hashes):
    entries = bytearray()
    if not 1 <= len(expected_hashes) <= 256:
        raise ValueError("invalid Uke SSC file count")
    offset = (HEADER.size + ENTRY.size * len(expected_hashes) + 4095) & ~4095
    with path.open("wb+") as output:
        output.seek(offset)
        for name, digest in sorted(expected_hashes.items()):
            if Path(name).is_absolute() or any(part in {"", ".", ".."} for part in name.split("/")):
                raise ValueError(f"unsafe Uke SSC filename: {name!r}")
            key = ("/" + name).encode("ascii")
            data = (root / name).read_bytes()
            if len(key) >= 104 or not data or hashlib.sha256(data).hexdigest() != digest:
                raise ValueError(f"invalid Uke SSC input: {name}")
            offset = (output.tell() + 7) & ~7
            output.seek(offset)
            entries.extend(ENTRY.pack(key, offset, len(data)))
            output.write(data)
        size = output.tell()
        output.seek(0)
        output.write(HEADER.pack(MAGIC, len(expected_hashes), size))
        output.write(entries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--images", type=Path, required=True, help="verified OTA's partition images")
    parser.add_argument("--output-dir", type=Path, required=True, help="new private local output directory")
    parser.add_argument("--dump-erofs", default="dump.erofs", help="dump.erofs with --cat support")
    args = parser.parse_args()
    try:
        if args.output_dir.exists() or args.output_dir.is_symlink():
            raise FileExistsError(args.output_dir)
        args.output_dir.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".uke-ssc-build-", dir=args.output_dir.parent) as scratch:
            root = Path(scratch) / "files"
            subprocess.run([
                sys.executable, Path(__file__).with_name("stage-uke-ssc-oem.py"), "--include-adsp",
                "--images", args.images, "--output", root, "--dump-erofs", args.dump_erofs,
            ], check=True)
            manifest = json.loads((root / "manifest.json").read_text())
            stage = Path(scratch) / "bundle"
            stage.mkdir(mode=0o700)
            bundle = stage / BUNDLE
            write_bundle(bundle, root, manifest["file_sha256"])
            with bundle.open("rb") as source:
                manifest["bundle"] = {"name": BUNDLE, "bytes": bundle.stat().st_size,
                                      "sha256": hashlib.file_digest(source, "sha256").hexdigest()}
            (stage / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
            if args.output_dir.exists() or args.output_dir.is_symlink():
                raise FileExistsError(args.output_dir)
            stage.rename(args.output_dir)
        print(args.output_dir / BUNDLE)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
