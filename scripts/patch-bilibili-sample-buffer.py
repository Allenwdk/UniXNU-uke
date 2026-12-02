#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare a local Bilibili 9.21.0 IPA for installation through AppSync."""

import argparse
from copy import copy
import hashlib
import os
from pathlib import Path
import shutil
import tempfile
import zipfile


EXECUTABLE = "Payload/bili-universal.app/bili-universal"
ORIGINAL_SHA256 = "72f247c5623b523034ccc41e6cd88cb7a2985509431d10c92df593a3139112b2"
# -[BFCPlayerControllerV2 renderForItem:] selects 3 for offscreen OpenGL ES.
# Selection 0 follows the app's existing IJKSampleBufferWrapView path.
RENDERER_OFFSET = 0x0BE40174
BGR_OFFSCREEN = bytes.fromhex("74008052")  # mov w20, #3
SAMPLE_BUFFER = bytes.fromhex("14008052")  # mov w20, #0


def patch(source: Path, destination: Path) -> None:
    if destination.exists():
        raise ValueError(f"destination already exists: {destination}")

    with zipfile.ZipFile(source) as original:
        members = original.infolist()
        if len({member.filename for member in members}) != len(members):
            raise ValueError("IPA contains duplicate member names")
        if EXECUTABLE not in original.namelist():
            raise ValueError("IPA is missing the Bilibili app executable")

        # Leave the embedded entitlements available to AppSync's bundle signer.
        # The changed executable must be re-signed during installation.
        with tempfile.TemporaryDirectory(dir=destination.parent) as directory:
            temporary = Path(directory) / destination.name
            with zipfile.ZipFile(temporary, "w") as package:
                package.comment = original.comment
                for member in members:
                    with original.open(member) as before:
                        if member.filename == EXECUTABLE:
                            executable = before.read()
                            instruction = executable[RENDERER_OFFSET:RENDERER_OFFSET + 4]
                            if hashlib.sha256(executable).hexdigest() != ORIGINAL_SHA256 or instruction != BGR_OFFSCREEN:
                                raise ValueError("expected the audited arm64 Bilibili 9.21.0 (92100100) executable")
                            executable = (executable[:RENDERER_OFFSET] + SAMPLE_BUFFER
                                          + executable[RENDERER_OFFSET + 4:])
                            executable_sha = hashlib.sha256(executable).hexdigest()
                            package.writestr(copy(member), executable)
                        else:
                            with package.open(copy(member), "w") as after:
                                shutil.copyfileobj(before, after, 1024 * 1024)

            with zipfile.ZipFile(temporary) as package:
                if package.namelist() != original.namelist():
                    raise ValueError("IPA member order changed")
                for member in members:
                    written = package.getinfo(member.filename)
                    if written.file_size != member.file_size:
                        raise ValueError(f"size changed: {member.filename}")
                    if member.filename != EXECUTABLE and written.CRC != member.CRC:
                        raise ValueError(f"content changed: {member.filename}")
                with package.open(EXECUTABLE) as executable_file:
                    if hashlib.file_digest(executable_file, "sha256").hexdigest() != executable_sha:
                        raise ValueError("patched executable readback differs")
            temporary.chmod(0o600)
            os.link(temporary, destination)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original", type=Path, help="local unencrypted 9.21.0 IPA")
    parser.add_argument("output", type=Path, help="new IPA for AppSync")
    args = parser.parse_args()
    try:
        patch(args.original, args.output)
    except (OSError, ValueError, zipfile.BadZipFile) as error:
        parser.exit(1, f"{error}\n")
    print(args.output)


if __name__ == "__main__":
    main()
