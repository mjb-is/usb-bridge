#!/usr/bin/env python3
"""Write manifest.json for a release folder.

    release-manifest.py DIR VERSION TAG COMMIT PRERELEASE

Every file in DIR except manifest.json itself is listed with its size,
SHA-256 and a platform label. SHA256SUMS.txt is listed too (labelled
"Checksums"); it covers every other file.
"""
import hashlib
import json
import os
import re
import sys
from datetime import datetime, timezone


def platform(name: str) -> str:
    n = name.lower()
    if n == "sha256sums.txt":
        return "Checksums"
    if "esp32" in n:
        chip = "ESP32-P4" if "esp32p4" in n else "ESP32-S3"
        return f"{chip} firmware (full flash image)" if n.endswith("-full.bin") else f"{chip} firmware (OTA update)"
    arm = re.search(r"arm64|aarch64", n) is not None
    arch = "ARM64" if arm else "x64"
    if n.endswith(".deb"):
        return f"Debian and Ubuntu {arch} (.deb)"
    if n.endswith(".rpm"):
        return f"Fedora and RHEL {arch} (.rpm)"
    if n.endswith(".pkg.tar.zst"):
        return f"Arch Linux {arch} (.pkg.tar.zst)"
    if n.endswith(".msi"):
        return f"Windows {arch} (MSI)"
    if n.startswith("usb-bridge-setup") and n.endswith(".exe"):
        return f"Windows {arch} (setup program)"
    if n.startswith("usbbridge-gui"):
        return f"Desktop app, Windows {arch}" if n.endswith(".exe") else f"Desktop app, Linux {arch}"
    if n.startswith("usbbridge-tray"):
        return f"Tray icon, Windows {arch}" if n.endswith(".exe") else f"Tray icon, Linux {arch}"
    if n.startswith("usbbridge"):
        osname = "Windows" if n.endswith(".exe") else "Linux"
        return f"Command line, {osname} {arch}"
    return "Other"


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    d, version, tag, commit, pre = sys.argv[1:6]
    files = []
    for name in sorted(os.listdir(d)):
        p = os.path.join(d, name)
        if name == "manifest.json" or not os.path.isfile(p):
            continue
        files.append({"name": name, "size": os.path.getsize(p), "sha256": sha256(p), "platform": platform(name)})
    manifest = {
        "version": version,
        "tag": tag,
        "commit": commit,
        "prerelease": pre.lower() == "true",
        "date": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "files": files,
    }
    with open(os.path.join(d, "manifest.json"), "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    print(f"manifest.json: {len(files)} files")


if __name__ == "__main__":
    main()
