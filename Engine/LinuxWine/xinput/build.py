#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Ready's XInput for the Linux x86-64 Wine (ready_xinput.c), one library per name.

usage: build.py --mingw LLVM_MINGW --output DIR
Writes xinput1_1.dll, xinput1_2.dll, xinput1_3.dll, xinput1_4.dll and xinput9_1_0.dll, marked as Wine builtins:
the Linux Wine package carries them in place of Wine's own (Scripts/build_ready.py).
"""
import argparse
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
INCLUDE = HERE.parents[2] / 'Sources/ReadyInput/include'
COMMON = ['XInputGetState@2', 'XInputSetState@3', 'XInputGetCapabilities@4', 'XInputEnable@5',
          'XInputGetBatteryInformation@7', 'XInputGetKeystroke@8']
EXPORTS = {
    'xinput1_1': ['XInputGetState', 'XInputSetState', 'XInputGetCapabilities', 'XInputEnable',
                  'XInputGetDSoundAudioDeviceGuids'],
    'xinput1_2': ['XInputGetState', 'XInputSetState', 'XInputGetCapabilities', 'XInputEnable',
                  'XInputGetDSoundAudioDeviceGuids'],
    'xinput1_3': [*COMMON, 'XInputGetDSoundAudioDeviceGuids@6', 'XInputGetStateEx@100 NONAME',
                  'XInputWaitForGuideButton@101 NONAME', 'XInputCancelGuideButtonWait@102 NONAME',
                  'XInputPowerOffController@103 NONAME'],
    'xinput1_4': [*COMMON, 'XInputGetAudioDeviceIds@10', 'XInputGetStateEx@100 NONAME',
                  'XInputWaitForGuideButton@101 NONAME', 'XInputCancelGuideButtonWait@102 NONAME',
                  'XInputPowerOffController@103 NONAME', 'XInputGetBaseBusInformation@104 NONAME',
                  'XInputGetCapabilitiesEx@108 NONAME'],
    'xinput9_1_0': ['XInputGetState', 'XInputSetState', 'XInputGetCapabilities', 'XInputGetDSoundAudioDeviceGuids'],
}


def mark_builtin(path):
    """Wine takes a library for one of its own when the 32 bytes after the DOS header start with this
    (server/mapping.c). Its own then wins over a game's copy in the game's folder, with load order "b"."""
    data = bytearray(path.read_bytes())
    lfanew = int.from_bytes(data[0x3c:0x40], 'little')
    if data[:2] != b'MZ' or lfanew < 0x60:
        raise SystemExit(f'{path.name}: no room for the builtin signature')
    data[0x40:0x60] = b'Wine builtin DLL'.ljust(32, b'\0')
    path.write_bytes(bytes(data))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mingw', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    clang = args.mingw / 'bin/x86_64-w64-mingw32-clang'
    for name, exports in EXPORTS.items():
        lines = [f'LIBRARY {name}', 'EXPORTS']
        for entry in exports:
            symbol = entry.split('@')[0]
            if symbol == 'XInputGetBaseBusInformation':  # not offered: resolves to "not supported"
                entry = entry.replace(symbol, 'XInputGetBaseBusInformation=XInputPowerOffController', 1)
            lines.append('    ' + entry.replace('@', ' @'))
        definition = args.output / f'{name}.def'
        definition.write_text('\n'.join(lines) + '\n')
        subprocess.run([clang, '-O2', '-Wall', '-Wextra', '-Werror', '-shared', f'-I{INCLUDE}', HERE / 'ready_xinput.c',
                        definition, '-o', args.output / f'{name}.dll', '-Wl,--kill-at', '-static-libgcc'], check=True)
        definition.unlink()
        mark_builtin(args.output / f'{name}.dll')
        print(args.output / f'{name}.dll')


if __name__ == '__main__':
    main()
