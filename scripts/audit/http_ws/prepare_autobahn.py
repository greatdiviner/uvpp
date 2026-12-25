#!/usr/bin/env python3
"""Fetch the official Autobahn|Testsuite image rootfs without Docker.

The upstream `autobahntestsuite` PyPI package is Python 2 code and cannot be
installed on a modern Python. The maintained build ships inside the Docker
image `crossbario/autobahn-testsuite`. This helper pulls that image's layers
straight from Docker Hub through the registry HTTP API and unpacks them into a
directory so the audit can chroot into it (root or `unshare -r`).

Usage: prepare_autobahn.py [DEST]   (default: /tmp/abts/rootfs)
"""
import io
import json
import os
import sys
import tarfile
import urllib.request

REPO = "crossbario/autobahn-testsuite"
TAG = "latest"


def get(url: str, headers: dict[str, str] | None = None, timeout: int = 120) -> bytes:
    req = urllib.request.Request(url, headers=headers or {})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def main() -> int:
    dest = sys.argv[1] if len(sys.argv) > 1 else "/tmp/abts/rootfs"
    token = json.loads(
        get(f"https://auth.docker.io/token?service=registry.docker.io&scope=repository:{REPO}:pull")
    )["token"]
    accept = ", ".join(
        [
            "application/vnd.docker.distribution.manifest.v2+json",
            "application/vnd.docker.distribution.manifest.list.v2+json",
            "application/vnd.oci.image.manifest.v1+json",
            "application/vnd.oci.image.index.v1+json",
        ]
    )
    manifest = json.loads(
        get(f"https://registry-1.docker.io/v2/{REPO}/manifests/{TAG}", {"Authorization": f"Bearer {token}", "Accept": accept})
    )
    if "manifests" in manifest:  # multi-arch index: pick linux/amd64
        digest = next(m["digest"] for m in manifest["manifests"] if m.get("platform", {}).get("architecture") == "amd64")
        manifest = json.loads(
            get(f"https://registry-1.docker.io/v2/{REPO}/manifests/{digest}", {"Authorization": f"Bearer {token}", "Accept": accept})
        )
    layers = manifest["layers"]
    os.makedirs(dest, exist_ok=True)
    for idx, layer in enumerate(layers):
        digest = layer["digest"]
        print(f"[{idx + 1}/{len(layers)}] {digest[:19]} ({layer.get('size', 0) // 1024} KiB)", flush=True)
        blob = get(f"https://registry-1.docker.io/v2/{REPO}/blobs/{digest}", {"Authorization": f"Bearer {token}"}, timeout=600)
        with tarfile.open(fileobj=io.BytesIO(blob), mode="r:*") as tar:
            for member in tar.getmembers():
                base = os.path.basename(member.name)
                if base.startswith(".wh."):  # whiteout: remove the masked path
                    target = os.path.join(dest, os.path.dirname(member.name), base[4:])
                    if os.path.isdir(target):
                        import shutil

                        shutil.rmtree(target, ignore_errors=True)
                    elif os.path.exists(target):
                        os.remove(target)
                    continue
                try:
                    tar.extract(member, dest, filter="fully_trusted")
                except Exception:
                    pass
    wstest = os.path.join(dest, "opt/pypy/bin/wstest")
    if not os.path.exists(wstest):
        print("wstest not found after unpack", file=sys.stderr)
        return 1
    print(f"ready: {wstest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
