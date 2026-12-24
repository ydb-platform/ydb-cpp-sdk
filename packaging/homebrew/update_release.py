"""Generate Homebrew metadata once both macOS release archives are published."""

import json
import re
import subprocess
import sys
from pathlib import Path


MANIFEST = Path(__file__).with_name("release.json")


def release_metadata(release):
    tag = release["tag_name"]
    if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", tag):
        sys.exit(f"Unexpected SDK tag {tag}")

    version = tag[1:]
    metadata = {"version": version}
    assets = {asset["name"]: asset for asset in release["assets"]}
    for package in ("ydb-cpp-sdk", "ydb-odbc"):
        name = f"{package}-{version}-macos-arm64.tar.gz"
        asset = assets.get(name)
        if not asset or asset["state"] != "uploaded":
            # The SDK and ODBC workflows each call this script after uploading.
            print(f"Waiting for {name}. Keeping the previous Homebrew release.")
            return None

        digest = asset.get("digest") or ""
        if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
            sys.exit(f"Invalid SHA256 for {name}")
        metadata[package] = {
            "url": asset["browser_download_url"],
            "sha256": digest.removeprefix("sha256:"),
        }
    return metadata


def main():
    release = json.loads(subprocess.check_output([
        "gh", "api", "repos/ydb-platform/ydb-cpp-sdk/releases/latest",
    ]))
    if len(sys.argv) > 1 and release["tag_name"] != sys.argv[1]:
        print(f"Skipping {sys.argv[1]}. The latest stable release is {release['tag_name']}.")
        return

    metadata = release_metadata(release)
    if not metadata:
        return
    if MANIFEST.exists():
        current = json.loads(MANIFEST.read_text())["version"]
        if tuple(map(int, metadata["version"].split("."))) < tuple(map(int, current.split("."))):
            sys.exit(f"Refusing to downgrade the Homebrew packages from {current}")

    MANIFEST.write_text(json.dumps(metadata, indent=2) + "\n")


if __name__ == "__main__":
    main()
