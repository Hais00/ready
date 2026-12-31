#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the Qt Quick SDR/HDR page and scanout tests on the explicit SwiftShader ICD."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

SCENE = Path(__file__).resolve().parents[1]
ROOT = SCENE.parents[2]


def run(args, folder):
    qt = args.qt.resolve(strict=True)
    driver = args.driver.resolve(strict=True)
    if driver.name != 'libvk_swiftshader.dylib' or b'SwiftShader' not in driver.read_bytes():
        raise ValueError('This probe requires the Ready test SwiftShader driver')
    for shader in ('ready-web-hdr.vert', 'ready-web-hdr.frag', 'ready-display-hdr.comp'):
        subprocess.run([qt/'bin/qsb', *(['--batchable'] if shader.endswith('.vert') else []), '--msl', '20',
                        '-o', folder/(shader+'.qsb'), SCENE/shader], check=True)
    version = '6.7.3'
    hosted = ROOT/'Sources/ReadyHostedView'
    subprocess.run(['xcrun', 'clang', '-std=gnu11', '-I', hosted/'include', '-c', hosted/'ReadyWebFrame.c', '-o', folder/'frame.o'], check=True)
    subprocess.run(['xcrun', 'clang++', '-std=c++17', '-O2', '-include', 'arm_acle.h', '-F', qt/'lib',
                    '-I', qt/'include', '-I', args.vulkan.resolve(strict=True)/'include', '-I', hosted/'include',
                    *[f'-I{qt}/include/{m}/{p}' for m in ['QtGui','QtCore'] for p in ['',version,version+'/'+m]],
                    '-framework', 'QtCore', '-framework', 'QtGui', '-framework', 'QtQuick', '-framework', 'QtQml',
                    f'-Wl,-rpath,{qt}/lib', SCENE/'tests/web_hdr.cpp', folder/'frame.o', '-o', folder/'hdr'], check=True)
    if args.compile_only:
        return
    # Qt uses our QPlatformVulkanInstance and the ICD directly. Make default
    # driver discovery impossible even if a different loader is installed.
    env = dict(PATH='/usr/bin:/bin', TMPDIR=str(folder), HOME=str(folder), READY_WINE_GPU='0',
               QT_QPA_PLATFORM='offscreen', QT_QPA_PLATFORM_PLUGIN_PATH=str(qt/'share/qt/plugins/platforms'),
               QT_QUICK_BACKEND='rhi', QSG_RHI_BACKEND='vulkan', QT_VULKAN_LIB=str(driver), QML_DISABLE_DISK_CACHE='1',
               VK_DRIVER_FILES='/dev/null', VK_ICD_FILENAMES='/dev/null', VK_LOADER_LAYERS_DISABLE='~all~')
    subprocess.run([folder/'hdr', driver, folder], cwd=folder, env=env, check=True, timeout=60)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qt', type=Path, default=Path('/opt/homebrew/opt/qt'))
    parser.add_argument('--vulkan', type=Path, required=True)
    parser.add_argument('--driver', type=Path, required=True)
    parser.add_argument('--compile-only', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='ready-qt-hdr-') as temp:
        run(args, Path(temp))
