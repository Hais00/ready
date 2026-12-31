#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Render three React Bits Sound Lab presets into optional Ready resources."""

import argparse
import concurrent.futures
import hashlib
import http.client
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import urllib.request
import wave

COMMIT = "283ef4333d9a0d4cf8a7a22a45529cd14f266692"
UPSTREAM = f"https://raw.githubusercontent.com/DavidHDev/react-bits/{COMMIT}"
LAB = "src/tools/sound-lab"
FILES = {
    "LICENSE.md": "4bdd1fa59a6b7d5954bc3b213dbc34e455c635a94bbcecf9293553797d0fad02",
    "src/sounds/js/react-bits-sound.js": "2757e7e8ae4122432d84dc5382cfe6cdadd24aa99b3d5102069336c8bb817c65",
    f"{LAB}/sounds/interface.js": "8b8fd44ea848c1d19c7d354228646cbae3ba8a1d746b97361b5aa1720560d871",
    f"{LAB}/sounds/kit.js": "825113850c64b29c464560abf4dab21bffca9880fb2ac192f46e4e51b3835863",
    f"{LAB}/sounds/samples.js": "781cb7b4479ce43c31a933f3219b2727fc169baa15ff22f3c58319504db1345c",
    f"{LAB}/export/wav.js": "8ec70d85cc82baa26dac9201761762d03850ea924ab2d0ae59c0dc3ce7ef8159",
}
NAMES = ("pebble", "pebble-back", "crest", "lantern")


def fetch(name):
    with urllib.request.urlopen(f"{UPSTREAM}/{name}", timeout=8) as response:
        data = response.read(2_000_000)
    if hashlib.sha256(data).hexdigest() != FILES[name]:
        raise ValueError(f"Unexpected digest for {name}")
    return data.decode("utf-8")


def javascript(inputs):
    def module(name, returns):
        source = inputs[name]
        # Pinning the exact bytes makes this limited import/export adaptation
        # independent of future changes to the upstream modules.
        source = re.sub(r"^import\s+\{[^}]*\}\s+from\s+['\"][^'\"]+['\"];\s*", "", source, flags=re.M)
        source = re.sub(r"^export\s+\{[^}]*\};\s*", "", source, flags=re.M)
        source = re.sub(r"^export ", "", source, flags=re.M)
        return "(() => {\n" + source + f"\nreturn {{ {returns} }};\n}})();\n"

    return (
        "const { KEYCAP, THOCK } = " + module(f"{LAB}/sounds/samples.js", "KEYCAP, THOCK")
        + "const { blip, bell, bubble, chord, fmbell, glass, hz, keys, knock, pluck, room, "
          "round, scatter, sweep, tine, vibe, wood } = "
        + module(f"{LAB}/sounds/kit.js",
                 "blip, bell, bubble, chord, fmbell, glass, hz, keys, knock, pluck, room, "
                 "round, scatter, sweep, tine, vibe, wood")
        + "const { INTERFACE } = " + module(f"{LAB}/sounds/interface.js", "INTERFACE")
        + "const { renderSound } = " + module("src/sounds/js/react-bits-sound.js", "renderSound")
        + "const { encodeWav } = " + module(f"{LAB}/export/wav.js", "encodeWav")
        + """
const sounds = {};
for (const [file, preset, pitch] of [
    ['pebble', 'pebble', 0], ['pebble-back', 'pebble', -7],
    ['crest', 'crest', 0], ['lantern', 'lantern', 0]
]) {
    const {recipe} = INTERFACE.find(sound => sound.id === preset);
    const audio = await renderSound(recipe, {pitch}, {sampleRate: 48000, channels: 2});
    const bytes = new Uint8Array(await encodeWav(audio).arrayBuffer());
    let binary = '';
    for (let i = 0; i < bytes.length; i += 8192) {
        binary += String.fromCharCode(...bytes.subarray(i, i + 8192));
    }
    sounds[file] = btoa(binary);
}
return sounds;
"""
    )


def stage(resources):
    """Stage atomically when network inputs and system WebKit are available."""
    resources = Path(resources)
    target = resources / "ReadyInterfaceSounds"
    try:
        # A reused resident bundle can contain a previous render. Its staging
        # copy follows the current build's opt-out and source availability.
        if target.is_symlink() or target.exists() and not target.is_dir():
            raise ValueError("Unexpected ReadyInterfaceSounds resource")
        if target.is_dir():
            shutil.rmtree(target)
        if os.environ.get("READY_INTERFACE_SOUNDS") == "0":
            return False
        resources.mkdir(parents=True, exist_ok=True)
        # Keep upstream source and the offline renderer in a disposable build area.
        with tempfile.TemporaryDirectory(prefix=".ready-sounds-", dir=resources) as temporary:
            work = Path(temporary)
            output = work / "output"
            output.mkdir()
            with concurrent.futures.ThreadPoolExecutor(max_workers=len(FILES)) as pool:
                inputs = dict(zip(FILES, pool.map(fetch, FILES)))
            script = work / "render.js"
            script.write_text(javascript(inputs), encoding="utf-8")
            renderer = work / "render"
            source = Path(__file__).with_name("render_interface_sounds.m")
            subprocess.run(
                ["/usr/bin/clang", "-fobjc-arc", "-fblocks", "-framework", "AppKit",
                 "-framework", "WebKit", str(source), "-o", str(renderer)],
                check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
            )
            subprocess.run([str(renderer), str(script), str(output)], check=True,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
            for name in NAMES:
                with wave.open(str(output / f"{name}.wav")) as sound:
                    if (sound.getnchannels(), sound.getsampwidth(), sound.getframerate()) != (2, 3, 48000):
                        raise ValueError(f"Invalid export format for {name}")
                    if not 0 < sound.getnframes() <= 48000 * 10:
                        raise ValueError(f"Invalid export duration for {name}")
            (output / "LICENSE-react-bits.md").write_text(inputs["LICENSE.md"], encoding="utf-8")
            (output / "SOURCE.txt").write_text(
                f"React Bits Sound Lab Interface exports by David Haz\n"
                f"https://github.com/DavidHDev/react-bits/tree/{COMMIT}\n"
                "Pebble, Crest and Lantern with standard settings. Pebble back is pitched -7 semitones.\n",
                encoding="utf-8",
            )
            output.rename(target)
    except (OSError, ValueError, http.client.HTTPException, EOFError, subprocess.SubprocessError, wave.Error) as error:
        print(f"Ready interface sounds unavailable ({type(error).__name__}).")
        return False
    return True


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", type=Path, help="app Resources directory")
    args = parser.parse_args()
    stage(args.resources)
