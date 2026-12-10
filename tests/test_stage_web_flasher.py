#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

from __future__ import annotations

import hashlib
import pathlib
import sys
import tempfile
import unittest
from unittest.mock import patch

_TOOLS_DIR = str(pathlib.Path(__file__).resolve().parent.parent / "tools")
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

import stage_web_flasher  # noqa: E402


class StageWebFlasherTests(unittest.TestCase):
    def test_stages_both_upgrade_and_full_variants_when_available(self) -> None:
        upgrade_bytes = b"upgrade-fwpkg-payload"
        full_bytes = b"full-fwpkg-payload"
        upgrade_sha = hashlib.sha256(upgrade_bytes).hexdigest()
        full_sha = hashlib.sha256(full_bytes).hexdigest()

        fake_release = {
            "tag_name": "v1.0.0",
            "name": "Near-DAP v1.0.0",
            "published_at": "2026-12-10T00:00:00Z",
            "html_url": "https://github.com/example/repo/releases/tag/v1.0.0",
            "body": "Initial release",
            "assets": [
                {"name": stage_web_flasher.FIRMWARE},
                {"name": stage_web_flasher.FULL_FIRMWARE},
                {"name": stage_web_flasher.CHECKSUMS},
            ],
        }

        def fake_gh_download(cmd, check=False):
            self.assertTrue(check)
            dir_idx = cmd.index("--dir") + 1
            out_dir = pathlib.Path(cmd[dir_idx])
            (out_dir / stage_web_flasher.FIRMWARE).write_bytes(upgrade_bytes)
            (out_dir / stage_web_flasher.FULL_FIRMWARE).write_bytes(full_bytes)
            (out_dir / stage_web_flasher.CHECKSUMS).write_text(
                f"{upgrade_sha}  {stage_web_flasher.FIRMWARE}\n"
                f"{full_sha}  {stage_web_flasher.FULL_FIRMWARE}\n",
                encoding="utf-8",
            )

        with tempfile.TemporaryDirectory() as tmp:
            site = pathlib.Path(tmp)
            with (
                patch.object(stage_web_flasher, "latest_release", return_value=fake_release),
                patch.object(stage_web_flasher.subprocess, "run", side_effect=fake_gh_download),
            ):
                meta = stage_web_flasher.stage_firmware("example/repo", site)

            self.assertEqual(meta["sha256"], upgrade_sha)
            self.assertEqual(meta["size"], len(upgrade_bytes))
            self.assertEqual(meta["variants"]["upgrade"]["sha256"], upgrade_sha)
            self.assertEqual(meta["variants"]["full"]["sha256"], full_sha)
            self.assertEqual((site / "firmware" / stage_web_flasher.FIRMWARE).read_bytes(), upgrade_bytes)
            self.assertEqual((site / "firmware" / stage_web_flasher.FULL_FIRMWARE).read_bytes(), full_bytes)

    def test_stages_legacy_upgrade_only_release(self) -> None:
        upgrade_bytes = b"legacy-upgrade-only"
        upgrade_sha = hashlib.sha256(upgrade_bytes).hexdigest()

        fake_release = {
            "tag_name": "v0.9.0",
            "assets": [
                {"name": stage_web_flasher.FIRMWARE},
                {"name": stage_web_flasher.CHECKSUMS},
            ],
        }

        def fake_gh_download(cmd, check=False):
            out_dir = pathlib.Path(cmd[cmd.index("--dir") + 1])
            (out_dir / stage_web_flasher.FIRMWARE).write_bytes(upgrade_bytes)
            (out_dir / stage_web_flasher.CHECKSUMS).write_text(
                f"{upgrade_sha}  {stage_web_flasher.FIRMWARE}\n",
                encoding="utf-8",
            )

        with tempfile.TemporaryDirectory() as tmp:
            site = pathlib.Path(tmp)
            with (
                patch.object(stage_web_flasher, "latest_release", return_value=fake_release),
                patch.object(stage_web_flasher.subprocess, "run", side_effect=fake_gh_download),
            ):
                meta = stage_web_flasher.stage_firmware("example/repo", site)

            self.assertEqual(set(meta["variants"].keys()), {"upgrade"})
            self.assertFalse((site / "firmware" / stage_web_flasher.FULL_FIRMWARE).exists())
            self.assertEqual((site / "firmware" / stage_web_flasher.FIRMWARE).read_bytes(), upgrade_bytes)

    def test_rejects_mismatched_full_checksum_without_staging(self) -> None:
        upgrade_bytes = b"upgrade-ok"
        upgrade_sha = hashlib.sha256(upgrade_bytes).hexdigest()

        fake_release = {
            "tag_name": "v1.0.1",
            "assets": [
                {"name": stage_web_flasher.FIRMWARE},
                {"name": stage_web_flasher.FULL_FIRMWARE},
                {"name": stage_web_flasher.CHECKSUMS},
            ],
        }

        def fake_gh_download(cmd, check=False):
            out_dir = pathlib.Path(cmd[cmd.index("--dir") + 1])
            (out_dir / stage_web_flasher.FIRMWARE).write_bytes(upgrade_bytes)
            (out_dir / stage_web_flasher.FULL_FIRMWARE).write_bytes(b"corrupted-full")
            (out_dir / stage_web_flasher.CHECKSUMS).write_text(
                f"{upgrade_sha}  {stage_web_flasher.FIRMWARE}\n"
                f"{'0' * 64}  {stage_web_flasher.FULL_FIRMWARE}\n",
                encoding="utf-8",
            )

        with tempfile.TemporaryDirectory() as tmp:
            site = pathlib.Path(tmp)
            with (
                patch.object(stage_web_flasher, "latest_release", return_value=fake_release),
                patch.object(stage_web_flasher.subprocess, "run", side_effect=fake_gh_download),
                self.assertRaises(ValueError),
            ):
                stage_web_flasher.stage_firmware("example/repo", site)
            self.assertFalse((site / "firmware").exists())
