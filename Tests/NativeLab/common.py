# SPDX-License-Identifier: GPL-3.0-only
"""What the lab's commands share: checks, digests, signatures, cards and the build of a part."""
import hashlib
import os
from pathlib import Path
import re
import select
import stat
import subprocess as sp
import time

LOCAL_MAIN = 'Contents/MacOS/ReadyEngine'
LOCAL_SEAL = 'Contents/_CodeSignature/CodeResources'

# Development cards. The engine itself never depends on a model.
CARDS = {'amd': ('Vega 64', 0x1002, 0x687f), 'nvidia': ('RTX 2080 Ti', 0x10de, 0x1e07)}


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def card_id(vendor):
    return '%04x:%04x' % CARDS[vendor][1:]


def cdhash(path):
    output = sp.check_output(['codesign', '-dvvv', path], stderr=sp.STDOUT, text=True)
    return next(line.split('=', 1)[1] for line in output.splitlines() if line.startswith('CDHash='))


def sign(identity, path, *extra):
    # codesign says on every success that it replaced a signature.
    done = sp.run(['codesign', '--force', '--sign', identity, '--timestamp=none', *extra, path], stderr=sp.PIPE, text=True)
    require(done.returncode == 0, f'codesign could not sign {path.name}: {done.stderr.strip()}')


def signing_identity(app):
    """The development identity of a signed app. The lab signs with nothing else."""
    info = sp.check_output(['codesign', '-dvv', app], stderr=sp.STDOUT, text=True)
    identity = next((x.split('=', 1)[1] for x in info.splitlines() if x.startswith('Authority=')), '')
    require(identity.startswith('Apple Development:'), 'Use a development-signed host')
    return identity


def local_file(app, relative):
    file = app/relative
    info = file.lstat()
    require(file.resolve(strict=True) == file and stat.S_ISREG(info.st_mode)
            and info.st_uid in (0, os.geteuid()) and not info.st_mode & 0o022,
            f'Invalid signed in-process runtime component: {Path(relative).name}')
    return file


def load_commands(image):
    """(command, offset, length) of every load command of an ARM64 Mach-O, each checked."""
    import struct
    require(len(image) >= 32, 'Invalid Mach-O')
    magic, cpu, _, _, count, size, _, _ = struct.unpack_from('<8I', image)
    limit = 32+size
    require((magic, cpu) == (0xfeedfacf, 0x100000c) and limit <= len(image) and count <= size//8, 'Invalid Mach-O')
    offset, found = 32, []
    for _ in range(count):
        require(offset+8 <= limit, 'Missing Mach-O load command')
        command, length = struct.unpack_from('<II', image, offset)
        require(length >= 8 and length % 8 == 0 and offset+length <= limit, 'Invalid Mach-O load command')
        found.append((command, offset, length))
        offset += length
    require(offset == limit, 'Invalid Mach-O load commands')
    return found


def launcher_code(app):
    """The resource seal is embedded in the main Mach-O signature after signing."""
    import struct
    image = local_file(app, LOCAL_MAIN).read_bytes()
    commands = load_commands(image)
    require(struct.unpack_from('<I', image, 12)[0] == 2, 'Invalid launcher Mach-O')
    signed = [(offset, length) for command, offset, length in commands if command == 0x1d]
    require(len(signed) == 1 and signed[0][1] == 16, 'Missing or invalid launcher signature')
    start, amount = struct.unpack_from('<II', image, signed[0][0]+8)
    require(start >= 32+struct.unpack_from('<I', image, 20)[0] and amount and start+amount == len(image),
            'Invalid launcher signature span')
    # Include load commands and every other byte up to the embedded signature.
    return hashlib.sha256(image[:start]).hexdigest()


def line_of(pipe, wanted, seconds):
    """The first line that starts with wanted. The driver may print others before it."""
    limit, held = time.monotonic()+seconds, b''
    while (left := limit-time.monotonic()) > 0 and select.select([pipe], [], [], left)[0]:
        byte = os.read(pipe.fileno(), 1)
        if not byte:
            break
        held = b'' if byte == b'\n' and not held.startswith(wanted) else held+byte
        if held.endswith(b'\n'):
            return held
    return None


# What the client's ELF loader opens with NVIDIA's ICD for Vulkan (Engine/Backend/src/nvml_elf_probe.c). The
# last two are optional there. Launcher: NativeInProcess.Driver.
NVIDIA_LIBRARIES = ('libnvidia-rmapi-tegra', 'libnvidia-glsi', 'libnvidia-gpucomp', 'libnvidia-eglcore', 'libnvidia-glvkspirv')
NVIDIA_OPTIONAL = ('libnvidia-rtcore', 'libdrm.so.2')


def driver_files(app, vendor):
    """The user-space Vulkan driver of a card in this app, the ICD first."""
    engine = app/'Contents/Resources/Engine'
    profile = local_file(engine, 'linux-gpu-profile.conf').read_text()
    icd = re.search(rf'^{vendor}\.icd=@/(\S+)$', profile, re.M)
    require(icd is not None, f'The app names no Vulkan driver for {vendor}')
    first = local_file(engine, icd[1])
    found = [first]
    if vendor == 'nvidia':
        version = first.name[first.name.index('.so.'):]
        found += [local_file(first.parent, name+version) for name in NVIDIA_LIBRARIES]
        for name in NVIDIA_OPTIONAL:
            name = name if '.so' in name else name+version
            if (first.parent/name).exists():
                found.append(local_file(first.parent, name))
    for file in found:
        with file.open('rb') as f:
            head = f.read(20)
        require(head[:4] == b'\x7fELF' and head[18:20] == b'\xb7\x00', f'{file.name} is not an ARM64 ELF library')
    return found
