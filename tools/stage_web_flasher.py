#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory
from urllib.error import HTTPError
from urllib.request import Request, urlopen

FIRMWARE = "e528h-near-dap.fwpkg"
CHECKSUMS = "SHA256SUMS.txt"
ROOT = Path(__file__).resolve().parent.parent


def latest_release(repository):
    request = Request(
        f"{os.environ['GITHUB_API_URL']}/repos/{repository}/releases/latest",
        headers={
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {os.environ['GH_TOKEN']}",
        },
    )
    try:
        with urlopen(request, timeout=20) as response:
            return json.load(response)
    except HTTPError as error:
        if error.code == 404:
            return None
        raise


def stage_firmware(repository, site):
    release = latest_release(repository)
    if not release:
        print("No stable release found. Local firmware selection will be available.")
        return None

    asset_names = {asset["name"] for asset in release["assets"]}
    if not {FIRMWARE, CHECKSUMS}.issubset(asset_names):
        print("Latest release is missing its firmware or checksum. Local firmware selection will be available.")
        return None

    tag = release["tag_name"]
    with TemporaryDirectory() as directory:
        subprocess.run(
            ["gh", "release", "download", "--repo", repository, "--dir", directory,
             "--pattern", FIRMWARE, "--pattern", CHECKSUMS, "--", tag],
            check=True,
        )
        assets = Path(directory)
        checksums = (assets / CHECKSUMS).read_text(encoding="utf-8-sig")
        pattern = rf"^([0-9a-fA-F]{{64}})[ \t]+\*?(?:\./)?{re.escape(FIRMWARE)}[ \t]*$"
        matches = re.findall(pattern, checksums, flags=re.MULTILINE)
        firmware = assets / FIRMWARE
        digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
        if len(matches) != 1 or digest != matches[0].lower():
            raise ValueError(f"{FIRMWARE} does not match {CHECKSUMS} for {tag}")

        (site / "firmware").mkdir()
        shutil.copyfile(firmware, site / "firmware" / FIRMWARE)
        notes = (release.get("body") or "").strip()
        return {
            "tag": tag,
            "name": (release.get("name") or tag).strip(),
            "publishedAt": release.get("published_at"),
            "url": release.get("html_url"),
            "size": firmware.stat().st_size,
            "sha256": digest,
            "notes": notes,
        }


def stage_site(repository, site):
    shutil.copytree(ROOT / "web", site)
    shutil.copyfile(ROOT / "LICENSE", site / "LICENSE")
    metadata = {"repository": repository, "firmware": stage_firmware(repository, site)}
    (site / "release.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    stage_site(os.environ["GITHUB_REPOSITORY"], Path(sys.argv[1]))
