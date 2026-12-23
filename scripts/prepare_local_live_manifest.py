#!/usr/bin/env python3
"""Generate a custom daemon-only OTA manifest while preserving official component metadata."""

import argparse
import hashlib
import json
import pathlib
import re


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest", type=pathlib.Path, default=pathlib.Path("firmware/manifest.json"))
    parser.add_argument("--output", type=pathlib.Path)
    parser.add_argument("--binary", type=pathlib.Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--url", required=True)
    parser.add_argument("--changelog", required=True)
    args = parser.parse_args()

    if not re.fullmatch(r"\d+\.\d+\.\d+", args.version):
        raise SystemExit(f"Version must be X.Y.Z: {args.version!r}")
    if not args.url.startswith(("https://github.com/", "https://raw.githubusercontent.com/")):
        raise SystemExit(f"Unsupported artifact URL: {args.url}")

    data = args.binary.read_bytes()
    if not (0 < len(data) <= 32 * 1024 * 1024):
        raise SystemExit(f"Daemon size is outside allowed range: {len(data)}")

    manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
    if manifest.get("device") != "yandexstation_2":
        raise SystemExit("Refusing non-yandexstation_2 manifest")
    for name in ("daemon", "launcher", "ime"):
        entry = manifest.get("files", {}).get(name)
        if not isinstance(entry, dict) or not entry.get("fileName"):
            raise SystemExit(f"Missing metadata for {name}")

    manifest["version"] = args.version
    manifest["changelog"] = args.changelog
    manifest["files"]["daemon"] = {
        "fileName": "openstationd",
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "url": args.url,
    }

    output = args.output or args.manifest
    output.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
