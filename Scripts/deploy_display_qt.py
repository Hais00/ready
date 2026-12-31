# SPDX-License-Identifier: GPL-3.0-only
"""Collect the Mach-O dependency closure of the development Qt renderer."""

import shutil
import subprocess
from pathlib import Path

MACHO_MAGIC = {bytes.fromhex(value) for value in (
    "feedface", "feedfacf", "cefaedfe", "cffaedfe", "cafebabe", "cafebabf",
)}
OFFSCREEN_PLUGIN = Path("PlugIns/platforms/libqoffscreen.dylib")


def run(*command):
    return subprocess.check_output(command, text=True, stderr=subprocess.STDOUT)


def is_binary(path):
    if path.is_symlink() or not path.is_file():
        return False
    with path.open("rb") as stream:
        return stream.read(4) in MACHO_MAGIC


def dependency_key(name, roots):
    if name.startswith("@rpath/"):
        return name.removeprefix("@rpath/")
    if name.startswith("/") and any(Path(name).is_relative_to(root) for root in roots):
        parts = Path(name).parts
        framework = next((index for index, part in enumerate(parts) if part.endswith(".framework")), None)
        return "/".join(parts[framework:]) if framework is not None else parts[-1]
    return None


def copy_dependency(key, original_name, frameworks, roots):
    relative = Path(key)
    if relative.is_absolute() or ".." in relative.parts:
        return False
    destination = frameworks / relative
    if destination.exists():
        return True
    candidates = [Path(original_name)] if original_name.startswith("/") else []
    candidates.extend(root / key for root in roots)
    source = next((path.resolve() for path in candidates if path.is_file()), None)
    if source is None:
        return False
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)
    if ".framework/" not in key:
        return True
    bundle = frameworks / key.split("/", 1)[0]
    version = destination.parent
    source_resources = source.parent / "Resources"
    if source_resources.is_dir():
        shutil.copytree(source_resources, version / "Resources", symlinks=True, dirs_exist_ok=True)
    links = [
        (bundle / "Versions/Current", version.name),
        (bundle / destination.name, f"Versions/Current/{destination.name}"),
    ]
    if (version / "Resources").is_dir():
        links.append((bundle / "Resources", "Versions/Current/Resources"))
    for link, to in links:
        if not link.is_symlink() and not link.exists():
            link.symlink_to(to)
    return True


def rewrite_dependencies(binary, frameworks, roots):
    imports = run("otool", "-L", str(binary)).splitlines()[1:]
    try:
        own = {line.strip() for line in run("otool", "-D", str(binary)).splitlines()[1:]}
    except subprocess.CalledProcessError:
        own = set()
    # A game loads these libraries too: @executable_path is then the game's folder.
    beside = binary.parent == frameworks
    prefix = "@loader_path/" if beside else "@executable_path/../Frameworks/"
    changes = []
    unresolved = set()
    for record in imports:
        name = record.strip().split(" (compatibility version", 1)[0]
        key = dependency_key(name, roots)
        if not key or name in own:
            continue
        if not copy_dependency(key, name, frameworks, roots):
            unresolved.add(f"{binary.name}: {name}")
            continue
        changes.extend(("-change", name, prefix + key))
    for line in run("otool", "-l", str(binary)).splitlines():
        tokens = line.strip().split()
        if len(tokens) == 4 and tokens[0] == "path" and tokens[1].startswith("/"):
            if any(Path(tokens[1]).is_relative_to(root) for root in roots):
                changes.extend(("-delete_rpath", tokens[1]))
    if changes:
        run("install_name_tool", *changes, str(binary))
    return unresolved


def install_offscreen_plugin(contents, qt):
    destination = contents / OFFSCREEN_PLUGIN
    if destination.exists() or destination.is_symlink():
        if not is_binary(destination):
            raise ValueError(f"Invalid Qt offscreen plugin in {destination}")
        return destination
    source = qt / "plugins/platforms/libqoffscreen.dylib"
    if not source.is_file():
        plugins = run(str(qt / "bin/qtpaths"), "--query", "QT_INSTALL_PLUGINS").strip()
        source = Path(plugins) / "platforms/libqoffscreen.dylib"
    if not is_binary(source.resolve()):
        raise FileNotFoundError(f"Missing Qt offscreen platform plugin in {qt}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)
    return destination


def deploy(app, qt, libpaths, qml, identity, extra_executables=()):
    contents = app / "Contents"
    client = contents / "MacOS/ReadyLibraryClient"
    if not is_binary(client):
        raise FileNotFoundError(f"Missing Qt library client in {client}")
    roots = [qt / "lib", *(path.resolve() for path in libpaths)]
    # Homebrew's Cellar, opt and lib prefixes resolve to the same installed recipes.
    if Path("/opt/homebrew/lib").is_dir():
        roots.extend((Path("/opt/homebrew/lib"), Path("/opt/homebrew")))
    command = [str(qt / "bin/macdeployqt"), str(app), f"-qmldir={qml}", "-verbose=1", "-no-strip",
               f"-codesign={identity}", *(f"-libpath={root}" for root in roots),
               *(f"-executable={binary}" for binary in (*extra_executables, client))]
    deployment = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if deployment.returncode:
        raise ValueError(f"macdeployqt exited with {deployment.returncode}:\n{deployment.stdout}")

    # macdeployqt can omit the offscreen plugin when auditing the owner.
    # Collect and relocate its imports alongside the other copied binaries.
    install_offscreen_plugin(contents, qt)
    frameworks = contents / "Frameworks"
    seen = set()
    unresolved = set()
    while pending := [path for path in contents.rglob("*") if path not in seen and is_binary(path)]:
        for path in pending:
            seen.add(path)
            unresolved.update(rewrite_dependencies(path, frameworks, roots))
    if unresolved:
        raise ValueError("Unresolved Qt imports:\n" + "\n".join(sorted(unresolved)))

    framework_bundles = set()
    for path in sorted(seen):
        if path == contents / "MacOS/ReadyEngine":
            continue
        framework = next((parent for parent in path.parents if parent.suffix == ".framework"), None)
        if framework:
            framework_bundles.add(framework)
        else:
            run("codesign", "--force", "--sign", identity, "--timestamp=none", str(path))
    for bundle in sorted(framework_bundles):
        run("codesign", "--force", "--sign", identity, "--timestamp=none", str(bundle))
    print(f"Deployed Qt with {len(seen)} Mach-O images and a complete import closure")
