#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A program that used Reflex ends while nvapi64.dll still holds its device: no access violation may follow.

usage: nvapi_exit.py --tree NVAPI_SOURCE --cross CROSS_FILE --work DIR -- WINE [ARGS...]
Builds nvapi64.dll with one more source file that fills the device table without a graphics card, and runs
three ends under the given Wine: ExitProcess, NvAPI_Unload before it, FreeLibrary. No GPU is used; with Ready's
engine set READY_WINE_GPU=0 and READY_WINE_SCREEN=off.
"""
import argparse, json, shutil, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
FILL = r'''
#include "nvapi_globals.h"
#include "nvapi/nvapi_d3d_low_latency_device.h"
struct Fake : IUnknown {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
};
extern "C" __declspec(dllexport) int test_fill() {
    static Fake fake;
    resourceFactory = std::make_unique<dxvk::NvapiResourceFactory>();
    nvapiAdapterRegistry = std::make_unique<dxvk::NvapiAdapterRegistry>(*resourceFactory);
    return dxvk::NvapiD3dLowLatencyDevice::GetOrCreate(&fake) != nullptr;
}
extern "C" __declspec(dllexport) void test_unload() { nvapiAdapterRegistry.reset(); }
'''
PROGRAM = r'''
#include <windows.h>
static LONG CALLBACK first(EXCEPTION_POINTERS *e) {
  if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) TerminateProcess(GetCurrentProcess(), 5);
  return EXCEPTION_CONTINUE_SEARCH;
}
int main(int c, char **v) {
  AddVectoredExceptionHandler(1, first);
  HMODULE m = LoadLibraryA(v[1]);
  if (!m || !((int (*)(void))(void *)GetProcAddress(m, "test_fill"))()) return 9;
  if (*v[2] == 'u') ((void (*)(void))(void *)GetProcAddress(m, "test_unload"))();
  if (*v[2] == 'f') FreeLibrary(m);
  ExitProcess(0);
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=Path, required=True)
    parser.add_argument('--cross', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('wine', nargs='+')
    args = parser.parse_args()
    work = args.work.resolve()
    tree, build = work / 'tree', work / 'build'
    if work.exists():
        raise SystemExit(f'{work} exists: name a new directory')
    work.mkdir(parents=True)
    shutil.copytree(args.tree, tree, symlinks=True)
    (tree / 'src/test_fill.cpp').write_text(FILL)
    for path, old, new in (('src/meson.build', "  'nvapi_interface.cpp',\n", "  'nvapi_interface.cpp', 'test_fill.cpp',\n"),
                           ('src/nvapi64.def', '    nvapi_QueryInterface @2', '    nvapi_QueryInterface @2\n    test_fill\n    test_unload')):
        text = (tree / path).read_text()
        assert text.count(old) == 1, path
        (tree / path).write_text(text.replace(old, new))
    options = json.loads((HERE.parent / 'source.json').read_text())['nvapi']['meson']
    subprocess.run(['meson', 'setup', '--cross-file', str(args.cross), '--buildtype', 'release', *options, str(build), str(tree)],
                   check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['ninja', '-C', str(build), 'src/nvapi64.dll'], check=True, stdout=subprocess.DEVNULL)
    clang = next(line.split("'")[1] for line in args.cross.read_text().splitlines() if line.startswith('c ='))
    (work / 'exit.c').write_text(PROGRAM)
    subprocess.run([clang, '-O1', str(work / 'exit.c'), '-o', str(work / 'exit.exe')], check=True)
    failed = 0
    for end in ('exit', 'unload', 'free'):
        code = subprocess.run([*args.wine, str(work / 'exit.exe'), 'Z:' + str(build / 'src/nvapi64.dll'), end],
                              stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=120).returncode
        print(f'{end}: {"ok" if code == 0 else f"FAILED ({code})"}')
        failed += code != 0
    raise SystemExit(failed)


if __name__ == '__main__':
    main()
