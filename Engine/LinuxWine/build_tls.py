#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Stage pinned Debian amd64 Schannel and client libraries in a fresh guest root."""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
LIB = "usr/lib/x86_64-linux-gnu/"
BUNDLE = "etc/ssl/certs/ca-certificates.crt"
RECEIPT = "usr/share/doc/ready-tls/packages.json"
CLIENT_RECEIPT = "usr/share/doc/ready-linux/client-libraries.json"
POOL = "https://deb.debian.org/"
# The live pool drops a package when a newer version replaces it. Debian's own archive keeps all of them.
ARCHIVES = ("20261215T000000Z", "20261222T000000Z")


def origins(src):
    if not src.startswith(POOL):
        raise ValueError("unapproved package origin")
    archive, path = src[len(POOL):].split("/", 1)
    return [src] + [f"https://snapshot.debian.org/archive/{archive}/{date}/{path}" for date in ARCHIVES]


def packages():
    return json.loads((HERE / "source.json").read_text())["tlsPackages"]


def client_lock():
    return json.loads((HERE / "client-libraries.json").read_text())


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def obtain(record, cache, download):
    src = record["url"]
    target = cache / src.rsplit("/", 1)[1]
    if not target.exists() and download:
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            partial = Path(tmp) / "download"
            for url in origins(src):
                done = subprocess.run(["curl", "--fail", "--silent", "--show-error", "--location", "--proto", "=https",
                                       "--proto-redir", "=https", "--connect-timeout", "30", "--speed-limit", "1000",
                                       "--speed-time", "60", "--retry", "2", url, "-o", partial])
                if done.returncode == 0:
                    break
            else:
                raise ValueError(f"No origin has {target.name}")
            if sha(partial) != record["sha256"]:
                raise ValueError(f"Incorrect guest package digest for {target.name}")
            partial.replace(target)
    if target.is_symlink() or not target.is_file() or target.stat().st_size != record["size"] or sha(target) != record["sha256"]:
        raise ValueError(f"Missing or incorrect guest package {target.name}")
    return target


def runtime_files(sources, *, client_root=None):
    """Select runtime libraries, their notices and the build-only headers.
    Never execute maintainer scripts. Only Mozilla roots from the pinned
    ca-certificates package contribute to the Windows trust store.
    """
    certs = {}
    files = {}
    for package, archive in sources.items():
        data = subprocess.check_output(["/usr/bin/ar", "-p", archive, "data.tar.xz"])
        notice = f"usr/share/doc/{package}/copyright"
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:xz") as tar:
            for member in tar:
                path = PurePosixPath(member.name)
                if path.is_absolute() or ".." in path.parts:
                    raise ValueError("Unsafe package path")
                name = str(path)
                if member.isdir():
                    continue
                if (package == "libatomic1" and name == "usr/share/doc/libatomic1"
                        and member.issym() and member.linkname == "gcc-14-base"):
                    # Debian shares this notice with the exact compiler
                    # version in the base image. Pin its bytes in our receipt.
                    source = client_root / "usr/share/doc/gcc-14-base/copyright"
                    if source.resolve(strict=True) != source or notice in files:
                        raise ValueError("Invalid shared GCC notice")
                    files[notice] = source.read_bytes()
                    continue
                if package == "ca-certificates" and name.startswith("usr/share/ca-certificates/mozilla/") and name.endswith(".crt"):
                    if not member.isfile() or name in certs:
                        raise ValueError("Unexpected CA archive entry")
                    pem = tar.extractfile(member).read().strip()
                    if not pem.startswith(b"-----BEGIN CERTIFICATE-----") or not pem.endswith(b"-----END CERTIFICATE-----"):
                        raise ValueError("Invalid CA certificate")
                    certs[name] = pem + b"\n"
                    continue
                if name == notice or package == "libx11-data" and name.startswith("usr/share/X11/"):
                    pass
                elif package == "libgnutls28-dev":
                    if not (name.startswith("usr/include/gnutls/") and name.endswith(".h") or name == LIB + "libgnutls.so"):
                        continue
                elif path.parent.as_posix() != LIB.rstrip("/") or (
                        ".so." not in path.name and not (client_root is not None and path.name.endswith(".so"))):
                    continue
                if name in files:
                    raise ValueError(f"Duplicate guest file {name}")
                if member.issym() and path.parent.as_posix() == LIB.rstrip("/") and PurePosixPath(member.linkname).name == member.linkname:
                    files[name] = member.linkname
                elif member.isfile():
                    files[name] = tar.extractfile(member).read()
                else:
                    raise ValueError(f"Unsupported guest archive entry {name}")
        if notice not in files:
            raise ValueError(f"Missing notice for {package}")
    for value in files.values():
        if isinstance(value, str) and LIB + value not in files:
            raise ValueError(f"Unresolved library link to {value}")
    if client_root is not None:
        required = ("libatomic.so.1", "libcurl.so.4", "libdbus-1.so.3", "libelf.so.1",
                    "libunwind.so.8", "libX11.so.6")
        if certs or not all(LIB + name in files for name in required):
            raise ValueError("Incomplete Linux client runtime")
        return files
    if not certs or LIB + "libgnutls.so.30" not in files or "usr/include/gnutls/gnutls.h" not in files:
        raise ValueError("Incomplete TLS runtime")
    files[BUNDLE] = b"".join(certs[name] for name in sorted(certs))
    return files


def inventory(files):
    return {name: ({"link": item} if isinstance(item, str) else {"sha256": hashlib.sha256(item).hexdigest()})
            for name, item in sorted(files.items())}


def verify_inventory(root, receipt, digest, inputs):
    root = root.resolve(strict=True)
    manifest = root / receipt
    if manifest.resolve() != manifest or not manifest.is_file() or sha(manifest) != digest:
        raise ValueError(f"Linux receipt differs from the pinned package set: {receipt}")
    record = json.loads(manifest.read_text())
    if record["packages"] != inputs:
        raise ValueError(f"Unexpected Linux packages in {receipt}")
    for rel, item in record["files"].items():
        f = root / rel
        if not f.is_relative_to(root) or f.parent.resolve() != f.parent:
            raise ValueError("Invalid Linux runtime root")
        if "link" in item:
            if not f.is_symlink() or str(f.readlink()) != item["link"] or not f.resolve(strict=True).is_relative_to(root):
                raise ValueError(f"Invalid guest link {rel}")
        elif f.is_symlink() or not f.is_file() or sha(f) != item["sha256"]:
            raise ValueError(f"Changed Linux guest file {rel}")
    return digest


def verify(root):
    spec = json.loads((HERE / "source.json").read_text())
    return verify_inventory(root, RECEIPT, spec["tlsReceiptSHA256"], spec["tlsPackages"])


def verify_client(root):
    spec = json.loads((HERE / "source.json").read_text())
    return verify_inventory(root, CLIENT_RECEIPT, spec["clientReceiptSHA256"], client_lock()["packages"])


def receipt_bytes(inputs, files):
    return (json.dumps({"packages": inputs, "files": inventory(files)}, sort_keys=True, indent=2) + "\n").encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-root", type=Path, help="existing Debian amd64 root including Vulkan")
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--verify", action="store_true", help="verify an existing output without modifying it")
    parser.add_argument("--output", type=Path, required=True, help="new directory outside the base root")
    parser.add_argument("--download", action="store_true", help="obtain missing pinned packages from Debian")
    args = parser.parse_args()
    if args.verify:
        verify(args.output)
        if (args.output / CLIENT_RECEIPT).exists() or (args.output / CLIENT_RECEIPT).is_symlink():
            verify_client(args.output)
        return
    if not args.cache or not args.base_root:
        parser.error("--base-root and --cache are required for staging")
    base = args.base_root.resolve(strict=True)
    output = args.output.resolve()
    if args.output.is_symlink() or output.exists() or output.is_relative_to(base):
        parser.error("Choose a fresh output directory outside the base root")
    args.cache.mkdir(parents=True, exist_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    inputs = packages()
    files = runtime_files({name: obtain(spec, args.cache, args.download) for name, spec in inputs.items()})
    files[RECEIPT] = receipt_bytes(inputs, files)
    clients = client_lock()["packages"]
    extra = runtime_files({name: obtain(spec, args.cache, args.download) for name, spec in clients.items()},
                          client_root=base)
    extra[CLIENT_RECEIPT] = receipt_bytes(clients, extra)
    if files.keys() & extra.keys():
        raise ValueError("Linux client libraries overlap the TLS package")
    files.update(extra)
    with tempfile.TemporaryDirectory(prefix=".ready-tls-", dir=output.parent) as temp:
        root = Path(temp) / "rootfs"
        shutil.copytree(base, root, symlinks=True)
        for rel, item in files.items():
            dest = root / rel
            if dest.parent.resolve() != dest.parent or dest.is_symlink() or dest.exists():
                raise ValueError(f"Unexpected existing Linux destination {rel}")
            dest.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(item, str):
                dest.symlink_to(item)
            else:
                with dest.open("xb") as f:
                    f.write(item)
                dest.chmod(0o644)
        verify(root)
        verify_client(root)
        root.rename(output)
    print("Verified Linux guest files", len(files), "client packages", len(clients),
          "trusted CA roots", files[BUNDLE].count(b"BEGIN CERTIFICATE"))


if __name__ == "__main__":
    main()
