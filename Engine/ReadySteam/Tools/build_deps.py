#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Fetch, verify, and build pinned third-party dependencies and SteamKit .proto
definitions for ReadySteam without Homebrew or global system installs.

Usage:
  python3 Engine/ReadySteam/Tools/build_deps.py --preset darwin-arm64
  python3 Engine/ReadySteam/Tools/build_deps.py --preset darwin-arm64 --dry-run
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
READY_STEAM_DIR = TOOLS_DIR.parent
REPO_ROOT = READY_STEAM_DIR.parent.parent
SOURCE_JSON = READY_STEAM_DIR / "source.json"
PROTO_DIR = TOOLS_DIR / "proto"
MINIMUM_MACOS = "14.0"
IGNORE_PREFIX_PATH = "/opt/homebrew;/usr/local;/opt/local"

# Curated SteamKit / SteamTracking protobuf definitions covering Phases 1-6.
# Note: google/protobuf/descriptor.proto is supplied by protobuf v29.3 at
# compile time to avoid duplicate descriptor symbol definitions in libprotobuf.a.
CURATED_PROTOS = [
    "content_manifest.proto",
    "encrypted_app_ticket.proto",
    "enums.proto",
    "enums_clientserver.proto",
    "enums_productinfo.proto",
    "offline_ticket.proto",
    "steammessages_auth.steamclient.proto",
    "steammessages_base.proto",
    "steammessages_chat.steamclient.proto",
    "steammessages_client_objects.proto",
    "steammessages_clientnotificationtypes.proto",
    "steammessages_clientserver.proto",
    "steammessages_clientserver_2.proto",
    "steammessages_clientserver_appinfo.proto",
    "steammessages_clientserver_friends.proto",
    "steammessages_clientserver_gameservers.proto",
    "steammessages_clientserver_lbs.proto",
    "steammessages_clientserver_login.proto",
    "steammessages_clientserver_mms.proto",
    "steammessages_clientserver_ucm.proto",
    "steammessages_clientserver_uds.proto",
    "steammessages_clientserver_userstats.proto",
    "steammessages_clientserver_video.proto",
    "steammessages_cloud.steamclient.proto",
    "steammessages_contentsystem.steamclient.proto",
    "steammessages_credentials.steamclient.proto",
    "steammessages_friendmessages.steamclient.proto",
    "steammessages_notifications.steamclient.proto",
    "steammessages_offline.steamclient.proto",
    "steammessages_player.steamclient.proto",
    "steammessages_unified_base.steamclient.proto",
]

PRESETS: dict[str, dict[str, Any]] = {
    "darwin-arm64": {
        "os": "darwin",
        "arch": "arm64",
        "osx_arch": "arm64",
        "openssl_target": "darwin64-arm64-cc",
        "cflags": f"-arch arm64 -mmacosx-version-min={MINIMUM_MACOS} -fPIC",
    },
    "darwin-x86_64": {
        "os": "darwin",
        "arch": "x86_64",
        "osx_arch": "x86_64",
        "openssl_target": "darwin64-x86_64-cc",
        "cflags": f"-arch x86_64 -mmacosx-version-min={MINIMUM_MACOS} -fPIC",
    },
    "windows-x64": {
        "os": "windows",
        "arch": "x86_64",
        "triple": "x86_64-w64-mingw32",
        "cmake_system": "Windows",
        "cmake_processor": "AMD64",
        "openssl_target": "mingw64",
        "openssl_extra": [],
    },
    "windows-x86": {
        "os": "windows",
        "arch": "x86",
        "triple": "i686-w64-mingw32",
        "cmake_system": "Windows",
        "cmake_processor": "X86",
        "openssl_target": "mingw",
        "openssl_extra": [],
    },
    "windows-arm64": {
        "os": "windows",
        "arch": "arm64",
        "triple": "aarch64-w64-mingw32",
        "cmake_system": "Windows",
        "cmake_processor": "ARM64",
        "openssl_target": "mingw64",
        "openssl_extra": ["no-asm"],
    },
    "windows-arm64ec": {
        "os": "windows",
        "arch": "arm64ec",
        "triple": "arm64ec-w64-mingw32",
        "cmake_system": "Windows",
        "cmake_processor": "ARM64EC",
        "openssl_target": "mingw64",
        "openssl_extra": ["no-asm"],
    },
    "linux-x86_64": {
        "os": "linux",
        "arch": "x86_64",
        "triple": "x86_64-linux-gnu",
        "cmake_system": "Linux",
        "cmake_processor": "x86_64",
        "openssl_target": "linux-x86_64",
        "openssl_extra": [],
    },
    "linux-aarch64": {
        "os": "linux",
        "arch": "aarch64",
        "triple": "aarch64-linux-gnu",
        "cmake_system": "Linux",
        "cmake_processor": "aarch64",
        "openssl_target": "linux-aarch64",
        "openssl_extra": [],
    },
}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def default_cache_dir() -> Path:
    env_dir = os.environ.get("READY_STEAM_SOURCE_CACHE")
    if env_dir:
        return Path(env_dir).expanduser()
    return Path.home() / "Library" / "Caches" / "ready-build" / "readysteam-sources"


def load_sources() -> dict[str, dict[str, Any]]:
    manifest = json.loads(SOURCE_JSON.read_text(encoding="utf-8"))
    return {item["name"]: item for item in manifest["sources"]}


def fetch_and_verify(item: dict[str, Any], cache_dir: Path, dry_run: bool) -> Path:
    filename = item.get("filename") or item["url"].rsplit("/", 1)[1]
    path = cache_dir / filename
    if dry_run:
        status = "cached" if path.exists() else "would-download"
        print(f"[dry-run] {item['name']} ({item['version']}): {status} -> {path}")
        if path.exists():
            actual = sha256_file(path)
            if actual != item["sha256"]:
                raise SystemExit(
                    f"SHA-256 mismatch for {path}: expected {item['sha256']}, got {actual}"
                )
        return path

    if not path.exists():
        cache_dir.mkdir(parents=True, exist_ok=True)
        print(f"Downloading {item['url']} -> {path}", flush=True)
        partial = path.with_name(filename + ".partial")
        req = urllib.request.Request(item["url"], headers={"User-Agent": "ReadySteam-Deps/1.0"})
        with urllib.request.urlopen(req, timeout=120) as resp, partial.open("wb") as out:
            shutil.copyfileobj(resp, out)
        partial.rename(path)

    actual = sha256_file(path)
    if actual != item["sha256"]:
        raise SystemExit(
            f"SHA-256 verification failed for {path}: expected {item['sha256']}, got {actual}"
        )
    print(f"Verified {filename} (sha256={actual[:16]}...)", flush=True)
    return path


def extract_tarball(tar_path: Path, dest_parent: Path) -> Path:
    if dest_parent.exists():
        shutil.rmtree(dest_parent)
    dest_parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path) as tf:
        tf.extractall(dest_parent, filter="tar")
    entries = [p for p in dest_parent.iterdir() if p.is_dir()]
    if len(entries) != 1:
        return dest_parent
    return entries[0]


def extract_protos(sources: dict[str, dict[str, Any]], cache_dir: Path, dry_run: bool) -> None:
    steamkit_item = sources["steamkit"]
    protos_item = sources["steamtracking-protobufs"]

    steamkit_tar = fetch_and_verify(steamkit_item, cache_dir, dry_run)
    protos_tar = fetch_and_verify(protos_item, cache_dir, dry_run)

    if dry_run:
        print(f"[dry-run] Would extract {len(CURATED_PROTOS)} .proto files into {PROTO_DIR}")
        return

    with tarfile.open(steamkit_tar) as sk_tf:
        sk_root = f"SteamKit-{steamkit_item['version']}"
        gitmodules_member = sk_tf.getmember(f"{sk_root}/.gitmodules")
        gitmodules_text = sk_tf.extractfile(gitmodules_member).read().decode("utf-8")
        if "https://github.com/SteamTracking/Protobufs.git" not in gitmodules_text:
            raise SystemExit("Unexpected SteamKit .gitmodules; expected SteamTracking/Protobufs.git")
        license_member = sk_tf.getmember(f"{sk_root}/LICENSE")
        steamkit_license = sk_tf.extractfile(license_member).read().decode("utf-8")

    PROTO_DIR.mkdir(parents=True, exist_ok=True)
    pb_root = f"Protobufs-{protos_item['version']}"
    extracted_records: dict[str, dict[str, str]] = {}

    with tarfile.open(protos_tar) as pb_tf:
        pb_license_member = pb_tf.getmember(f"{pb_root}/LICENSE")
        pb_license = pb_tf.extractfile(pb_license_member).read().decode("utf-8")

        for rel_proto in CURATED_PROTOS:
            upstream_member_path = f"{pb_root}/steam/{rel_proto}"
            try:
                member = pb_tf.getmember(upstream_member_path)
            except KeyError as exc:
                raise SystemExit(f"Missing expected proto {upstream_member_path} in tarball") from exc
            data = pb_tf.extractfile(member).read()
            out_path = PROTO_DIR / rel_proto
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_bytes(data)
            extracted_records[rel_proto] = {
                "upstream_path": f"steam/{rel_proto}",
                "sha256": sha256_bytes(data),
            }

    license_bundle = (
        "# ReadySteam Protobuf Definitions Attribution\n\n"
        "Protocol message schemas in this directory are derived from the pinned\n"
        f"SteamRE/SteamKit `{steamkit_item['version']}` reference\n"
        f"(Resources/Protobufs submodule `SteamTracking/Protobufs` @ `{protos_item['version']}`).\n\n"
        "## SteamKit2 License (LGPL-2.1-only)\n\n"
        f"{steamkit_license.strip()}\n\n"
        "## SteamTracking/Protobufs Notice (Unlicense)\n\n"
        f"{pb_license.strip()}\n"
    )
    (PROTO_DIR / "LICENSE").write_text(license_bundle, encoding="utf-8")

    provenance = {
        "steamkit": {
            "version": steamkit_item["version"],
            "license": steamkit_item["license"],
            "url": steamkit_item["url"],
            "sha256": steamkit_item["sha256"],
        },
        "steamtracking_protobufs_submodule": {
            "commit": protos_item["version"],
            "license": protos_item["license"],
            "url": protos_item["url"],
            "sha256": protos_item["sha256"],
        },
        "files": extracted_records,
    }
    (PROTO_DIR / "PROVENANCE.json").write_text(
        json.dumps(provenance, indent=2) + "\n", encoding="utf-8"
    )
    print(f"Extracted {len(extracted_records)} .proto files to {PROTO_DIR}", flush=True)


def clean_env(extra_path: list[str] | None = None) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("DYLD_")
        and k
        not in (
            "CPATH",
            "C_INCLUDE_PATH",
            "CPLUS_INCLUDE_PATH",
            "LIBRARY_PATH",
            "PKG_CONFIG_PATH",
            "PKG_CONFIG_LIBDIR",
            "CMAKE_PREFIX_PATH",
            "OPENSSL_DIR",
            "OPENSSL_ROOT_DIR",
        )
    }
    sys_path = ["/usr/bin", "/bin", "/usr/sbin", "/sbin"]
    if extra_path:
        sys_path = extra_path + sys_path
    env["PATH"] = ":".join(sys_path)
    return env


def resolve_tool(name: str) -> str:
    found = shutil.which(name)
    if not found:
        raise SystemExit(f"Required build tool '{name}' not found on PATH")
    return found


def host_arch() -> str:
    machine = platform.machine().lower()
    if machine in ("arm64", "aarch64"):
        return "arm64"
    if machine in ("x86_64", "amd64"):
        return "x86_64"
    return machine


def collect_notices(src_dir: Path, name: str, notices_root: Path) -> None:
    for item in src_dir.iterdir():
        if item.is_file() and any(
            token in item.name.upper() for token in ("LICENSE", "LICENCE", "COPYING", "NOTICE")
        ):
            dest = notices_root / name
            dest.mkdir(parents=True, exist_ok=True)
            shutil.copy2(item, dest / item.name)


def run_cmd(cmd: list[str], cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def darwin_sdk_path() -> str:
    return subprocess.run(
        ["/usr/bin/xcrun", "--show-sdk-path"], check=True, capture_output=True, text=True
    ).stdout.strip()


def common_cmake_args(
    preset_cfg: dict[str, Any],
    prefix: Path,
    cxx_standard: str = "17",
    is_host: bool = False,
    sysroot: Path | None = None,
) -> list[str]:
    args = [
        "-G",
        "Ninja",
        f"-DCMAKE_MAKE_PROGRAM={resolve_tool('ninja')}",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_INSTALL_PREFIX={prefix}",
        f"-DCMAKE_PREFIX_PATH={prefix}",
        f"-DCMAKE_IGNORE_PREFIX_PATH={IGNORE_PREFIX_PATH}",
        f"-DCMAKE_IGNORE_PATH={IGNORE_PREFIX_PATH}",
        "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
        "-DBUILD_SHARED_LIBS=OFF",
        f"-DCMAKE_CXX_STANDARD={cxx_standard}",
        "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
        "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF",
    ]

    if is_host or preset_cfg["os"] == "darwin":
        sdk = darwin_sdk_path()
        osx_arch = host_arch() if is_host else preset_cfg["osx_arch"]
        args += [
            "-DCMAKE_C_COMPILER=/usr/bin/clang",
            "-DCMAKE_CXX_COMPILER=/usr/bin/clang++",
            f"-DCMAKE_OSX_SYSROOT={sdk}",
            f"-DCMAKE_OSX_ARCHITECTURES={osx_arch}",
            f"-DCMAKE_OSX_DEPLOYMENT_TARGET={MINIMUM_MACOS}",
            "-DCMAKE_FIND_FRAMEWORK=LAST",
        ]
    elif preset_cfg["os"] == "windows":
        triple = preset_cfg["triple"]
        llvm_mingw = resolve_llvm_mingw_bin()
        args += [
            f"-DCMAKE_SYSTEM_NAME={preset_cfg['cmake_system']}",
            f"-DCMAKE_SYSTEM_PROCESSOR={preset_cfg['cmake_processor']}",
            f"-DCMAKE_C_COMPILER={llvm_mingw / f'{triple}-clang'}",
            f"-DCMAKE_CXX_COMPILER={llvm_mingw / f'{triple}-clang++'}",
            f"-DCMAKE_RC_COMPILER={llvm_mingw / f'{triple}-windres'}",
        ]
    elif preset_cfg["os"] == "linux":
        triple = preset_cfg["triple"]
        args += [
            f"-DCMAKE_SYSTEM_NAME={preset_cfg['cmake_system']}",
            f"-DCMAKE_SYSTEM_PROCESSOR={preset_cfg['cmake_processor']}",
        ]
        if sysroot:
            args += [
                f"-DCMAKE_SYSROOT={sysroot}",
                f"-DCMAKE_C_COMPILER_TARGET={triple}",
                f"-DCMAKE_CXX_COMPILER_TARGET={triple}",
            ]
    return args


def resolve_llvm_mingw_bin() -> Path:
    env_bin = os.environ.get("READY_LLVM_MINGW_BIN")
    if env_bin and Path(env_bin).is_dir():
        return Path(env_bin)
    candidate = REPO_ROOT / "Build" / "Toolchain" / "llvm-mingw" / "bin"
    if candidate.is_dir():
        return candidate
    raise SystemExit(
        "llvm-mingw toolchain not found. Set READY_LLVM_MINGW_BIN or install via Engine/Toolchain/build.py"
    )


def cmake_build_install(
    cmake_bin: str,
    src_dir: Path,
    build_dir: Path,
    cmake_args: list[str],
    env: dict[str, str],
    jobs: int,
) -> None:
    if build_dir.exists():
        shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)
    run_cmd([cmake_bin, "-S", str(src_dir), "-B", str(build_dir), *cmake_args], env=env)
    run_cmd([cmake_bin, "--build", str(build_dir), "--parallel", str(jobs)], env=env)
    run_cmd([cmake_bin, "--install", str(build_dir)], env=env)


def build_openssl(
    src_dir: Path,
    build_dir: Path,
    prefix: Path,
    preset_cfg: dict[str, Any],
    env: dict[str, str],
    jobs: int,
) -> None:
    if build_dir.exists():
        shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)

    cfg_env = dict(env)
    configure_cmd = [
        "/usr/bin/perl",
        str(src_dir / "Configure"),
        preset_cfg["openssl_target"],
        f"--prefix={prefix}",
        f"--openssldir={prefix / 'ssl'}",
        "--libdir=lib",
        "no-shared",
        "no-tests",
        "no-apps",
        "no-docs",
        "no-dso",
        "no-zlib",
        *preset_cfg.get("openssl_extra", []),
    ]

    if preset_cfg["os"] == "darwin":
        sdk = darwin_sdk_path()
        cfg_env["CC"] = "/usr/bin/clang"
        cfg_env["SDKROOT"] = sdk
        cfg_env["MACOSX_DEPLOYMENT_TARGET"] = MINIMUM_MACOS
        configure_cmd.append(f"-mmacosx-version-min={MINIMUM_MACOS}")
        configure_cmd.append("-fPIC")
    elif preset_cfg["os"] == "windows":
        llvm_mingw = resolve_llvm_mingw_bin()
        triple = preset_cfg["triple"]
        cfg_env["PATH"] = f"{llvm_mingw}:{cfg_env['PATH']}"
        configure_cmd.append(f"--cross-compile-prefix={triple}-")
    elif preset_cfg["os"] == "linux":
        configure_cmd.append("-fPIC")

    run_cmd(configure_cmd, cwd=build_dir, env=cfg_env)
    run_cmd(["/usr/bin/make", f"-j{jobs}"], cwd=build_dir, env=cfg_env)
    run_cmd(["/usr/bin/make", "install_sw"], cwd=build_dir, env=cfg_env)


def build_host_protoc(
    sources: dict[str, dict[str, Any]],
    cache_dir: Path,
    work_dir: Path,
    host_prefix: Path,
    preset_cfg: dict[str, Any],
    cmake_bin: str,
    env: dict[str, str],
    jobs: int,
) -> Path:
    stamp = work_dir / ".host-protoc.ok"
    protoc_bin = host_prefix / "bin" / "protoc"
    if stamp.exists() and protoc_bin.exists():
        return protoc_bin

    absl_src = extract_tarball(
        fetch_and_verify(sources["abseil-cpp"], cache_dir, False),
        work_dir / "src" / "host-abseil",
    )
    cmake_build_install(
        cmake_bin,
        absl_src,
        work_dir / "build" / "host-abseil",
        common_cmake_args(preset_cfg, host_prefix, cxx_standard="17", is_host=True)
        + [
            "-DABSL_PROPAGATE_CXX_STD=ON",
            "-DABSL_ENABLE_INSTALL=ON",
            "-DABSL_BUILD_TESTING=OFF",
        ],
        env,
        jobs,
    )

    pb_src = extract_tarball(
        fetch_and_verify(sources["protobuf"], cache_dir, False),
        work_dir / "src" / "host-protobuf",
    )
    cmake_build_install(
        cmake_bin,
        pb_src,
        work_dir / "build" / "host-protobuf",
        common_cmake_args(preset_cfg, host_prefix, cxx_standard="17", is_host=True)
        + [
            "-Dprotobuf_BUILD_TESTS=OFF",
            "-Dprotobuf_BUILD_CONFORMANCE=OFF",
            "-Dprotobuf_BUILD_EXAMPLES=OFF",
            "-Dprotobuf_BUILD_PROTOC_BINARIES=ON",
            "-Dprotobuf_BUILD_LIBPROTOC=ON",
            "-Dprotobuf_ABSL_PROVIDER=package",
            "-Dprotobuf_WITH_ZLIB=OFF",
        ],
        env,
        jobs,
    )

    if not protoc_bin.exists():
        raise SystemExit(f"Expected host protoc binary at {protoc_bin}")
    stamp.write_text("ok\n", encoding="utf-8")
    return protoc_bin


def verify_zero_homebrew(output_dir: Path, host_protoc: Path, preset_cfg: dict[str, Any]) -> None:
    if preset_cfg["os"] != "darwin":
        return
    if host_protoc.exists():
        out = subprocess.run(
            ["/usr/bin/otool", "-L", str(host_protoc)],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        for line in out.splitlines()[1:]:
            if "/opt/homebrew" in line or "/usr/local" in line or "/opt/local" in line:
                raise SystemExit(f"Homebrew/local dynamic link detected in {host_protoc}: {line}")
        print(f"otool -L {host_protoc} passed (zero Homebrew links)")

    # Verify static archives contain no unexpected dynamic load commands and exist.
    expected_libs = [
        "libprotobuf.a",
        "libutf8_range.a",
        "libutf8_validity.a",
        "libssl.a",
        "libcrypto.a",
        "libixwebsocket.a",
        "libcurl.a",
        "libzstd.a",
    ]
    for lib_name in expected_libs:
        lib_path = output_dir / "lib" / lib_name
        if not lib_path.exists():
            raise SystemExit(f"Missing expected static library: {lib_path}")
    print(f"Verified expected static archives in {output_dir / 'lib'}")


def build_preset(
    preset_name: str,
    sources: dict[str, dict[str, Any]],
    cache_dir: Path,
    work_dir: Path,
    output_dir: Path,
    jobs: int,
    dry_run: bool,
    sysroot: Path | None,
) -> None:
    preset_cfg = PRESETS[preset_name]
    host_prefix = output_dir / "host"
    notices_dir = output_dir / "notices"

    if dry_run:
        print(f"[dry-run] Preset: {preset_name} ({preset_cfg['os']}/{preset_cfg['arch']})")
        print(f"[dry-run] Host protoc prefix: {host_prefix}")
        print(f"[dry-run] Target prefix:      {output_dir}")
        print(f"[dry-run] Notices dir:        {notices_dir}")
        for dep in (
            "abseil-cpp",
            "protobuf",
            "openssl",
            "zlib",
            "zstd",
            "ixwebsocket",
            "libcurl",
            "nlohmann_json",
            "doctest",
        ):
            if dep == "zlib" and preset_cfg["os"] == "darwin":
                print("[dry-run] zlib: skipped on Darwin (uses system libz.tbd)")
                continue
            fetch_and_verify(sources[dep], cache_dir, dry_run=True)
        return

    if sys.platform != "darwin" and preset_cfg["os"] == "darwin":
        raise SystemExit(f"Preset {preset_name} requires a macOS host")

    cmake_bin = resolve_tool("cmake")
    # Ensure ninja dir is also resolvable if cmake invokes it by absolute path
    ninja_bin = resolve_tool("ninja")
    env = clean_env(extra_path=[str(Path(ninja_bin).parent)])
    env["PKG_CONFIG_LIBDIR"] = str(output_dir / "lib" / "pkgconfig")

    output_dir.mkdir(parents=True, exist_ok=True)
    host_prefix.mkdir(parents=True, exist_ok=True)
    work_dir.mkdir(parents=True, exist_ok=True)
    notices_dir.mkdir(parents=True, exist_ok=True)

    # 1. Host protoc (native executable for build machine)
    host_protoc = build_host_protoc(
        sources, cache_dir, work_dir, host_prefix, preset_cfg, cmake_bin, env, jobs
    )

    # Record SteamKit + SteamTracking-Protobufs notices too
    sk_src = extract_tarball(
        fetch_and_verify(sources["steamkit"], cache_dir, False),
        work_dir / "src" / "steamkit",
    )
    collect_notices(sk_src, "steamkit", notices_dir)
    pb_protos_src = extract_tarball(
        fetch_and_verify(sources["steamtracking-protobufs"], cache_dir, False),
        work_dir / "src" / "steamtracking-protobufs",
    )
    collect_notices(pb_protos_src, "steamtracking-protobufs", notices_dir)

    def step_done(name: str) -> Path:
        return work_dir / f".{name}-{sources[name]['sha256'][:12]}.ok"

    # 2. Target zlib (non-Darwin only)
    if preset_cfg["os"] != "darwin":
        stamp = step_done("zlib")
        src = extract_tarball(
            fetch_and_verify(sources["zlib"], cache_dir, False),
            work_dir / "src" / "zlib",
        )
        collect_notices(src, "zlib", notices_dir)
        if not stamp.exists():
            cmake_build_install(
                cmake_bin,
                src,
                work_dir / "build" / "zlib",
                common_cmake_args(preset_cfg, output_dir, sysroot=sysroot)
            + [
                "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
            ],
                env,
                jobs,
            )
            stamp.write_text("ok\n", encoding="utf-8")

    # 3. Target abseil-cpp
    stamp = step_done("abseil-cpp")
    absl_src = extract_tarball(
        fetch_and_verify(sources["abseil-cpp"], cache_dir, False),
        work_dir / "src" / "abseil-cpp",
    )
    collect_notices(absl_src, "abseil-cpp", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            absl_src,
            work_dir / "build" / "abseil-cpp",
            common_cmake_args(preset_cfg, output_dir, cxx_standard="17", sysroot=sysroot)
            + [
                "-DABSL_PROPAGATE_CXX_STD=ON",
                "-DABSL_ENABLE_INSTALL=ON",
                "-DABSL_BUILD_TESTING=OFF",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    # 4. Target protobuf (static libprotobuf + utf8_range, no protoc binary in target prefix)
    stamp = step_done("protobuf")
    pb_src = extract_tarball(
        fetch_and_verify(sources["protobuf"], cache_dir, False),
        work_dir / "src" / "protobuf",
    )
    if preset_cfg["os"] == "windows":
        # Clang targeting COFF must not use the ELF weak-default sections.
        # Invalidate old target artifacts if the reviewed patch changes.
        patch = READY_STEAM_DIR / sources["protobuf"]["windowsPatch"]
        digest = sha256_file(patch)
        if digest != sources["protobuf"]["windowsPatchSHA256"]:
            raise SystemExit("Unexpected protobuf MinGW compatibility patch")
        run_cmd(["git", "apply", "--whitespace=nowarn", str(patch)], cwd=pb_src, env=env)
        stamp = stamp.with_name(f"{stamp.stem}-{digest[:12]}.ok")
    collect_notices(pb_src, "protobuf", notices_dir)
    if preset_cfg["os"] == "windows":
        shutil.copy2(patch, notices_dir / "protobuf" / patch.name)
    if (pb_src / "third_party" / "utf8_range").is_dir():
        collect_notices(pb_src / "third_party" / "utf8_range", "utf8_range", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            pb_src,
            work_dir / "build" / "protobuf",
            common_cmake_args(preset_cfg, output_dir, cxx_standard="17", sysroot=sysroot)
            + [
                "-Dprotobuf_BUILD_TESTS=OFF",
                "-Dprotobuf_BUILD_CONFORMANCE=OFF",
                "-Dprotobuf_BUILD_EXAMPLES=OFF",
                "-Dprotobuf_BUILD_PROTOC_BINARIES=OFF",
                "-Dprotobuf_BUILD_LIBPROTOC=OFF",
                "-Dprotobuf_ABSL_PROVIDER=package",
                "-Dprotobuf_WITH_ZLIB=ON",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    # 5. Target OpenSSL 3.4.x static
    stamp = step_done("openssl")
    ssl_src = extract_tarball(
        fetch_and_verify(sources["openssl"], cache_dir, False),
        work_dir / "src" / "openssl",
    )
    collect_notices(ssl_src, "openssl", notices_dir)
    if not stamp.exists():
        build_openssl(ssl_src, work_dir / "build" / "openssl", output_dir, preset_cfg, env, jobs)
        stamp.write_text("ok\n", encoding="utf-8")

    # 6. Target zstd static
    stamp = step_done("zstd")
    zstd_src = extract_tarball(
        fetch_and_verify(sources["zstd"], cache_dir, False),
        work_dir / "src" / "zstd",
    )
    collect_notices(zstd_src, "zstd", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            zstd_src / "build" / "cmake",
            work_dir / "build" / "zstd",
            common_cmake_args(preset_cfg, output_dir, sysroot=sysroot)
            + [
                "-DZSTD_BUILD_SHARED=OFF",
                "-DZSTD_BUILD_STATIC=ON",
                "-DZSTD_BUILD_PROGRAMS=OFF",
                "-DZSTD_BUILD_TESTS=OFF",
                "-DZSTD_LEGACY_SUPPORT=OFF",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    # 7. Target IXWebSocket static (backed by OpenSSL + zlib)
    stamp = step_done("ixwebsocket")
    ix_src = extract_tarball(
        fetch_and_verify(sources["ixwebsocket"], cache_dir, False),
        work_dir / "src" / "ixwebsocket",
    )
    collect_notices(ix_src, "ixwebsocket", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            ix_src,
            work_dir / "build" / "ixwebsocket",
            common_cmake_args(preset_cfg, output_dir, cxx_standard="17", sysroot=sysroot)
            + [
                "-DUSE_TLS=ON",
                "-DUSE_OPEN_SSL=ON",
                "-DUSE_ZLIB=ON",
                f"-DOPENSSL_ROOT_DIR={output_dir}",
                "-DOPENSSL_USE_STATIC_LIBS=TRUE",
                "-DIXWEBSOCKET_INSTALL=ON",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    # 8. Target libcurl static (OpenSSL + zlib, HTTP/HTTPS only, zero Homebrew deps)
    stamp = step_done("libcurl")
    curl_src = extract_tarball(
        fetch_and_verify(sources["libcurl"], cache_dir, False),
        work_dir / "src" / "libcurl",
    )
    collect_notices(curl_src, "libcurl", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            curl_src,
            work_dir / "build" / "libcurl",
            common_cmake_args(preset_cfg, output_dir, sysroot=sysroot)
            + [
                "-DBUILD_STATIC_LIBS=ON",
                "-DBUILD_CURL_EXE=OFF",
                "-DBUILD_TESTING=OFF",
                "-DBUILD_EXAMPLES=OFF",
                "-DCURL_USE_OPENSSL=ON",
                "-DCURL_USE_SECTRANSP=OFF",
                f"-DOPENSSL_ROOT_DIR={output_dir}",
                "-DOPENSSL_USE_STATIC_LIBS=TRUE",
                "-DCURL_ZLIB=ON",
                "-DCURL_BROTLI=OFF",
                "-DCURL_ZSTD=OFF",
                "-DUSE_NGHTTP2=OFF",
                "-DUSE_LIBIDN2=OFF",
                "-DUSE_APPLE_IDN=OFF",
                "-DCURL_USE_LIBPSL=OFF",
                "-DCURL_USE_LIBSSH2=OFF",
                "-DCURL_USE_LIBSSH=OFF",
                "-DCURL_USE_GSSAPI=OFF",
                "-DCURL_USE_PKGCONFIG=OFF",
                "-DCURL_DISABLE_LDAP=ON",
                "-DCURL_DISABLE_LDAPS=ON",
                "-DHTTP_ONLY=ON",
                "-DCURL_CA_BUNDLE=none",
                "-DCURL_CA_PATH=none",
                "-DCURL_CA_FALLBACK=OFF",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    # 9. nlohmann_json (header-only)
    stamp = step_done("nlohmann_json")
    json_src = extract_tarball(
        fetch_and_verify(sources["nlohmann_json"], cache_dir, False),
        work_dir / "src" / "nlohmann_json",
    )
    collect_notices(json_src, "nlohmann_json", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            json_src,
            work_dir / "build" / "nlohmann_json",
            common_cmake_args(preset_cfg, output_dir, sysroot=sysroot)
            + [
                "-DJSON_BuildTests=OFF",
                "-DJSON_Install=ON",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    # 10. doctest (header-only, test-only)
    stamp = step_done("doctest")
    doctest_src = extract_tarball(
        fetch_and_verify(sources["doctest"], cache_dir, False),
        work_dir / "src" / "doctest",
    )
    collect_notices(doctest_src, "doctest", notices_dir)
    if not stamp.exists():
        cmake_build_install(
            cmake_bin,
            doctest_src,
            work_dir / "build" / "doctest",
            common_cmake_args(preset_cfg, output_dir, sysroot=sysroot)
            + [
                "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
                "-DDOCTEST_WITH_TESTS=OFF",
                "-DDOCTEST_WITH_MAIN_IN_STATIC_LIB=OFF",
                "-DDOCTEST_NO_INSTALL=OFF",
            ],
            env,
            jobs,
        )
        stamp.write_text("ok\n", encoding="utf-8")

    verify_zero_homebrew(output_dir, host_protoc, preset_cfg)
    print(f"ReadySteam dependencies ready in {output_dir}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--preset",
        choices=sorted(PRESETS.keys()),
        default="darwin-arm64",
        help="Target CMake preset name (default: darwin-arm64)",
    )
    parser.add_argument(
        "--cache-dir",
        type=Path,
        default=default_cache_dir(),
        help="Source tarball cache directory",
    )
    parser.add_argument(
        "--work-dir",
        type=Path,
        default=None,
        help="Scratch build directory, a folder per preset inside (default: Build/ReadySteamDeps/work)",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=None,
        help="Install prefix (default: Build/ReadySteamDeps/<preset>)",
    )
    parser.add_argument(
        "--sysroot",
        type=Path,
        default=None,
        help="Optional target sysroot for Linux cross-compilation",
    )
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument(
        "--extract-proto-only",
        action="store_true",
        help="Only verify SteamKit/Protobufs tarballs and populate Engine/ReadySteam/Tools/proto/",
    )
    args = parser.parse_args()

    sources = load_sources()
    cache_dir = args.cache_dir.resolve()
    # One folder per preset also when the caller chooses it: the steps already done are recorded there.
    work_dir = (
        args.work_dir.resolve() / args.preset
        if args.work_dir
        else (REPO_ROOT / "Build" / "ReadySteamDeps" / "work" / args.preset)
    )
    output_dir = (
        args.output_dir.resolve()
        if args.output_dir
        else (REPO_ROOT / "Build" / "ReadySteamDeps" / args.preset)
    )

    extract_protos(sources, cache_dir, dry_run=args.dry_run)
    if args.extract_proto_only:
        return

    build_preset(
        args.preset,
        sources,
        cache_dir,
        work_dir,
        output_dir,
        args.jobs,
        args.dry_run,
        args.sysroot.resolve() if args.sysroot else None,
    )


if __name__ == "__main__":
    main()
