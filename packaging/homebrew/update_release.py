"""Update the SDK and plugin formulae from the latest published GitHub release."""

import json
import re
import subprocess
import sys
from pathlib import Path


def main():
    release = json.loads(subprocess.check_output([
        "gh", "api", "repos/ydb-platform/ydb-cpp-sdk/releases/latest",
    ]))
    tag = release["tag_name"]
    if len(sys.argv) > 1 and tag != sys.argv[1]:
        print(f"Skipping {sys.argv[1]}. The latest stable release is {tag}.")
        return
    if not re.fullmatch(r"v\d+\.\d+\.\d+", tag):
        sys.exit(f"Unexpected SDK tag {tag}")

    version = tag[1:]
    name = f"ydb-cpp-sdk-{version}-macos-arm64.tar.gz"
    asset = next((a for a in release["assets"] if a["name"] == name), None)
    if not asset or not re.fullmatch(r"sha256:[0-9a-f]{64}", asset.get("digest") or ""):
        sys.exit(f"Missing release archive or SHA256 for {name}")

    helper = Path(__file__).with_name("build.rb")
    source = helper.read_text()
    pattern = r'^  RELEASE_VERSION = "(\d+\.\d+\.\d+)"\n  RELEASE_SHA256 = "[0-9a-f]{64}"$'
    current, = re.findall(pattern, source, re.MULTILINE)
    if tuple(map(int, version.split("."))) < tuple(map(int, current.split("."))):
        sys.exit(f"Refusing to downgrade the Homebrew SDK from {current} to {version}")
    sha256 = asset["digest"].split(":")[1]
    pin = f'  RELEASE_VERSION = "{version}"\n  RELEASE_SHA256 = "{sha256}"'
    helper.write_text(re.sub(pattern, pin, source, flags=re.MULTILINE))


if __name__ == "__main__":
    main()
