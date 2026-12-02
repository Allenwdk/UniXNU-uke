#!/usr/bin/env python3
"""Extract the SSC input files from a pinned Uke stock partition set."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile


RELEASE = "OS4.0.4.0.XOZCNXM"
OTA_SHA256 = "a881da419ade07a9168c61bd2540da6d4da66d27092a40a90288e759121802c8"
PARTITIONS = {
    "odm": "c5dee3787a7b69d1428704735fbefe595a7a1bc2ec63ec953502cd7c51562fe7",
    "vendor": "6c15eef1f768d8229834962a37491dd2e5aebfe410f26a23a4f4e06196a6f49f",
    "modem": "d13cd075665e3a91f4b2a1620dd704df45a7535503944c42c644e489f2d75e46",
    "dsp": "dccdbde27b63b2ae6a5f91d7e0d2013b06a01ecaddac677a3dfdb41c8234a595",
}
ADSP_METADATA = {
    "adsp.mdt": "03a802e54e029c4225026f20b8de9ab2d2a271a04d5802832679965ce74aa87c",
    "adsp_dtb.mdt": "179b0916b8b7eab3d3c7c4a876621425fe021f92e234f032d6a1e7547abc5550",
}
SENSOR_CONFIG = "/etc/sensors/config"
REG_CONFIG_SHA256 = "1955666f46427f102b2bf19a0018123fbc27cf6951d531a5e623823a0ed1ea35"
TPPE_SHA256 = "a2b8d61eb4ec8458c05ff11fbc9d8817f256d50f36e279feacf8199d62e9e6c1"
MISSING_ODM = {"ak7323.json", "sm7675_ak7323.json"}
CONFIG_NAME = re.compile(r"[a-zA-Z0-9_-]+\.json|json\.lst")


def require_hash(path, expected):
    with path.open("rb") as source:
        actual = hashlib.file_digest(source, "sha256").hexdigest()
    if actual != expected:
        raise ValueError(f"{path}: expected SHA-256 {expected}, got {actual}")


def read_config_dir(tool, image):
    output = subprocess.check_output([tool, "--ls", f"--path={SENSOR_CONFIG}", image], text=True)
    header, separator, rows = output.partition("NID TYPE  FILENAME\n")
    if not separator or "directory" not in header:
        raise ValueError(f"{image}: unrecognized dump.erofs directory listing")
    entries = {}
    for row in rows.splitlines():
        _, kind, name = row.split(maxsplit=2)
        if name in {".", ".."} and kind == "2":
            continue
        if kind != "1" or not CONFIG_NAME.fullmatch(name) or name in entries:
            raise ValueError(f"{image}: unexpected config directory entry {row!r}")
        entries[name] = subprocess.check_output(
            [tool, "--cat", f"--path={SENSOR_CONFIG}/{name}", image]
        )
    return entries


def mtype(image, name):
    return subprocess.check_output(["mtype", "-i", image, f"::image/{name}"])


def adsp_pieces(modem, metadata):
    listed = set(subprocess.check_output(["mdir", "-b", "-i", modem, "::image"], text=True).splitlines())
    files = {f"image/{name}": data for name, data in metadata.items()}
    for name in ("adspr.jsn", "adsps.jsn", "adspua.jsn", "battmgr.jsn"):
        files[f"image/{name}"] = mtype(modem, name)
    for name in metadata:
        stem = name.removesuffix(".mdt")
        pieces = {path.removeprefix("::/") for path in listed if re.fullmatch(f"::/image/{stem}\\.b[0-9]{{2}}", path)}
        for path in sorted(pieces):
            files[path] = mtype(modem, path.removeprefix("image/"))
        headers = files[f"image/{stem}.b00"]
        if len(headers) < 64 or headers[:4] != b"\x7fELF" or headers[5] != 1 or headers[4] not in (1, 2):
            raise ValueError(f"{stem}: invalid little-endian ELF headers")
        is_64 = headers[4] == 2
        offset = struct.unpack_from("<Q" if is_64 else "<I", headers, 32 if is_64 else 28)[0]
        entry_size, count = struct.unpack_from("<HH", headers, 54 if is_64 else 42)
        if entry_size != (56 if is_64 else 32) or not 1 <= count <= 64 or offset + entry_size * count > len(headers):
            raise ValueError(f"{stem}: invalid ELF program header table")
        for index in range(count):
            size = struct.unpack_from("<Q" if is_64 else "<I", headers,
                                      offset + entry_size * index + (32 if is_64 else 16))[0]
            if size and len(files.get(f"image/{stem}.b{index:02}", b"")) < size:
                raise ValueError(f"{stem}: missing or truncated split segment {index:02}")
    return files


def stage(args):
    if args.output.exists() or args.output.is_symlink():
        raise FileExistsError(args.output)
    images = {partition: args.images / f"{partition}.img" for partition in PARTITIONS}
    for partition, image in images.items():
        require_hash(image, PARTITIONS[partition])
    metadata = {name: mtype(images["modem"], name) for name in ADSP_METADATA}
    for name, data in metadata.items():
        if hashlib.sha256(data).hexdigest() != ADSP_METADATA[name]:
            raise ValueError(f"modem image: {name} does not match the pinned ADSP cohort")

    configs = {
        partition: read_config_dir(args.dump_erofs, images[partition])
        for partition in ("odm", "vendor")
    }
    names = set(configs["odm"]["json.lst"].decode("ascii").splitlines())
    missing = names - configs["odm"].keys()
    if any(not CONFIG_NAME.fullmatch(name) for name in names) or missing != MISSING_ODM:
        raise ValueError("the stock ODM config list has an unexpected missing-file set")
    reg_config = subprocess.check_output([
        args.dump_erofs, "--cat", "--path=/etc/sensors/sns_reg_config", images["vendor"],
    ])
    if hashlib.sha256(reg_config).hexdigest() != REG_CONFIG_SHA256:
        raise ValueError("vendor image: sns_reg_config does not match the pinned ADSP cohort")
    tppe = subprocess.check_output(["debugfs", "-R", "cat /adsp/sns_tppe.so", images["dsp"]])
    if hashlib.sha256(tppe).hexdigest() != TPPE_SHA256:
        raise ValueError("dsp image: sns_tppe.so does not match the pinned ADSP cohort")

    files = {
        f"{partition}{SENSOR_CONFIG}/{name}": data
        for partition, entries in configs.items()
        for name, data in entries.items()
    }
    files["vendor/etc/sensors/sns_reg_config"] = reg_config
    files["dsp/adsp/sns_tppe.so"] = tppe
    if args.include_adsp:
        files.update(adsp_pieces(images["modem"], metadata))
    manifest = {
        "board": "uke",
        "release": RELEASE,
        "ota_sha256": OTA_SHA256,
        "partition_sha256": PARTITIONS,
        "adsp_metadata_sha256": ADSP_METADATA,
        "missing_odm_files": sorted(MISSING_ODM),
        "file_sha256": {name: hashlib.sha256(data).hexdigest() for name, data in files.items()},
    }

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".uke-ssc-", dir=args.output.parent) as scratch:
        tree = Path(scratch) / "staged"
        tree.mkdir(mode=0o700)
        for name, data in files.items():
            destination = tree / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data)
        (tree / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        if args.output.exists() or args.output.is_symlink():
            raise FileExistsError(args.output)
        tree.rename(args.output)
    print(f"Staged {len(files)} files for {RELEASE} in {args.output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--images", type=Path, required=True, help="verified OTA's partition images")
    parser.add_argument("--output", type=Path, required=True, help="new private local output directory")
    parser.add_argument("--dump-erofs", default="dump.erofs", help="dump.erofs with --cat support")
    parser.add_argument("--include-adsp", action="store_true", help="also stage signed ELF metadata and split segments")
    args = parser.parse_args()
    try:
        stage(args)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
