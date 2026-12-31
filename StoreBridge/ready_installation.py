# SPDX-License-Identifier: GPL-3.0-only
"""Offline finalization of verified depot content; never run install scripts.

Wire fields follow SteamKit's ContentManifest.cs and DepotManifest.cs. Older
macOS depots omit Executable flags: an APPL bundle's verified Info.plist is
also authority for its declared, verified Mach-O executable.
"""
import contextlib,hashlib,os,pathlib,plistlib,stat,struct
from bridge import BridgeError

VERSION=1

def file_digest(stream, algorithm):
    """Keep the original digest algorithm on macOS system Python 3.9 too."""
    if hasattr(hashlib, 'file_digest'):
        return hashlib.file_digest(stream, algorithm)
    digest = hashlib.new(algorithm)
    for block in iter(lambda: stream.read(1024 * 1024), b''):
        digest.update(block)
    return digest


def fields(data):
    at=0
    def number():
        nonlocal at
        result=0
        for i in range(10):
            if at>=len(data):raise ValueError()
            byte=data[at];at+=1
            if i==9 and byte>1:raise ValueError()
            result|=(byte&127)<<(7*i)
            if byte<128:return result
        raise ValueError()
    while at<len(data):
        tag=number();wire=tag&7
        if tag>>3==0:raise ValueError()
        if wire==0:value=number()
        elif wire in (1,2,5):
            length=number() if wire==2 else (8 if wire==1 else 4)
            if length>len(data)-at:raise ValueError()
            value=data[at:at+length];at+=length
        else:raise ValueError()
        yield tag>>3,value

def single(data):
    result={}
    for key,value in fields(data):
        if key in result:raise ValueError()
        result[key]=value
    return result

def manifest_files(data,depot,manifest):
    sections={};at=0
    while at+4<=len(data):
        magic=struct.unpack_from('<I',data,at)[0];at+=4
        if magic==0x32c415ab:break
        if magic not in (0x71f617d0,0x1f4812be,0x1b81b817) or magic in sections or at+4>len(data):raise ValueError()
        length=struct.unpack_from('<I',data,at)[0];at+=4
        if length>len(data)-at:raise ValueError()
        sections[magic]=data[at:at+length];at+=length
    else:raise ValueError()
    if at!=len(data) or len(sections)!=3:raise ValueError()
    metadata=single(sections[0x1f4812be])
    if metadata.get(1)!=int(depot) or metadata.get(2)!=int(manifest) or metadata.get(4,0)!=0:raise ValueError()
    for key,mapping in fields(sections[0x71f617d0]):
        if key!=1 or not isinstance(mapping,bytes):raise ValueError()
        # Chunks repeat; only file-level fields are needed for finalization.
        item={}
        for field,value in fields(mapping):
            if field==6:continue
            if field in item:raise ValueError()
            item[field]=value
        name=item.get(1,b'').decode('utf-8').replace('\\','/')
        parts=pathlib.PurePosixPath(name).parts
        if not name or '\0'in name or name.startswith('/') or ':'in name or any(p in ('..','.')for p in parts):raise ValueError()
        yield '/'.join(parts),(item.get(2,0),item.get(3,0),item.get(5,b''),item.get(7,b''))

@contextlib.contextmanager
def owned_file(root,name):
    """Traverse directory descriptors without following aliases, including parents."""
    with contextlib.ExitStack() as stack:
        fd=os.open(root,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW);stack.callback(os.close,fd)
        parts=name.split('/')
        for part in parts[:-1]:
            fd=os.open(part,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW,dir_fd=fd);stack.callback(os.close,fd)
        file=os.open(parts[-1],os.O_RDONLY|os.O_NONBLOCK|os.O_NOFOLLOW,dir_fd=fd);stack.callback(os.close,file)
        info=os.fstat(file)
        if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.getuid() or info.st_nlink!=1:raise ValueError()
        yield file,info

@contextlib.contextmanager
def verified_file(root,name,entry):
    size,flags,digest,link=entry
    if flags&(64|512) or link or len(digest)!=20:raise ValueError()
    with owned_file(root,name) as (fd,info):
        if info.st_size!=size:raise ValueError()
        with os.fdopen(os.dup(fd),'rb') as stream:
            if file_digest(stream,'sha1').digest()!=digest:raise ValueError()
        os.lseek(fd,0,os.SEEK_SET)
        yield fd,info

def finalize_macos(root,manifests):
    try:
        files={}
        for depot,manifest,data in manifests:
            for name,entry in manifest_files(data,depot,manifest):
                if name in files and files[name]!=entry:raise ValueError()
                files[name]=entry
        executables={name for name,entry in files.items() if entry[1]&32 and not entry[1]&(64|512)}
        bundles=set()
        top_level=set()
        for name,entry in files.items():
            if not name.endswith('.app/Contents/Info.plist'):continue
            if entry[0]>1024*1024:raise ValueError()
            with verified_file(root,name,entry) as (fd,_):
                with os.fdopen(os.dup(fd),'rb') as stream:info=plistlib.load(stream)
            if info.get('CFBundlePackageType')!='APPL':continue
            executable=info.get('CFBundleExecutable')
            if not isinstance(executable,str) or not executable or executable in ('.','..') or any(c in executable for c in '/\\\0'):raise ValueError()
            path=name[:-len('Info.plist')]+'MacOS/'+executable
            if path not in files:raise ValueError()
            bundles.add(path);executables.add(path)
            bundle=name[:-len('/Contents/Info.plist')]
            if sum(part.lower().endswith('.app') for part in pathlib.PurePosixPath(bundle).parts)==1:
                top_level.add(bundle)
        for name in sorted(executables):
            with verified_file(root,name,files[name]) as (fd,info):
                if name in bundles:
                    from launch_resolver import verify_macos_executable
                    verify_macos_executable(root/name)
                if not info.st_mode&stat.S_IXUSR:
                    os.fchmod(fd,stat.S_IMODE(info.st_mode)|stat.S_IXUSR)
        return sorted(top_level)
    except (OSError,ValueError,TypeError,KeyError,UnicodeError,struct.error,plistlib.InvalidFileException):
        raise BridgeError('installation_finalization_failed','Verified macOS executable permissions could not be finalized') from None
