#!/usr/bin/env python3
"""Packs manifest.json and bin/jvc_projector into dist/ and writes the repository.json for it."""
import gzip
import hashlib
import io
import json
import os
import tarfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
URL = "https://github.com/sbr1nkmann/HarmonyNG.JVC"

with open(os.path.join(ROOT, "manifest.json"), encoding="utf-8") as f:
    m = json.load(f)
dist = os.path.join(ROOT, "dist")
os.makedirs(dist, exist_ok=True)
name = "%s-plugin-%s.tar.gz" % (m["id"], m["platform"])

# No times, owners or umask in it: the same files always give the same SHA-256
raw, size = io.BytesIO(), 0
with tarfile.open(fileobj=raw, mode="w", format=tarfile.USTAR_FORMAT) as tar:
    for path in m["files"]:
        with open(os.path.join(ROOT, path), "rb") as f:
            data = f.read()
        info = tarfile.TarInfo(path)
        info.size = len(data)
        info.mode = 0o755 if path.startswith("bin/") else 0o644
        tar.addfile(info, io.BytesIO(data))
        size += len(data)
archive = gzip.compress(raw.getvalue(), 9, mtime=0)
assert len(archive) <= 1024 * 1024, "the Hub takes at most 1 MB"
with open(os.path.join(dist, name), "wb") as f:
    f.write(archive)

entry = {k: m[k] for k in ("id", "name", "version", "platform", "min_harmony_version", "author", "description", "homepage")}
entry.update(download_url="%s/releases/download/v%s/%s" % (URL, m["version"], name),
             sha256=hashlib.sha256(archive).hexdigest(), unpacked_bytes=size,
             device_definition=m["device_definition"])
with open(os.path.join(dist, "repository.json"), "w", encoding="utf-8") as f:
    json.dump({"repo_name": "HarmonyNG.JVC", "repo_version": "1.0.0", "homepage": URL, "plugins": [entry]}, f, indent=2)
    f.write("\n")
print(name, len(archive), "bytes")
