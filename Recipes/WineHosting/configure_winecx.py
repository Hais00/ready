#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Generate matching WineCX headers/make commands; never builds/installs full Wine."""
import argparse,pathlib,os,subprocess,json,hashlib
p=argparse.ArgumentParser();p.add_argument('--root',type=pathlib.Path,required=True);p.add_argument('--source',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
if a.output.exists():raise RuntimeError('output must be new')
a.output.mkdir();(a.output/'source').symlink_to(a.source.resolve(),target_is_directory=True);build=a.output/'build';build.mkdir()
short=pathlib.Path('/tmp')/('ready-wine-hosting-root-'+str(os.getuid()))
if short.is_symlink():
 if short.resolve()!=a.root.resolve():raise RuntimeError('foreign short-root link')
elif short.exists():raise RuntimeError('foreign short-root path')
else:short.symlink_to(a.root.resolve(),target_is_directory=True)
runtime=short/'Runtime';deps=runtime/'wine-deps/lib';sdk=runtime/'vulkan-sdk-1.4.366';headers=runtime/'dependency-headers';freetype=sorted((headers/'freetype').glob('*/include/freetype2'));gnutls=sorted((headers/'gnutls').glob('*/include'))
if not freetype or not gnutls:raise RuntimeError('matching dependency headers missing')
env=dict(os.environ,PATH='/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/bin:/bin',CC='/usr/bin/clang -arch x86_64',CXX='/usr/bin/clang++ -arch x86_64',CROSSCC='/opt/homebrew/opt/llvm/bin/clang',CROSSCXX='/opt/homebrew/opt/llvm/bin/clang++',CFLAGS='-O2 -g0',CXXFLAGS='-O2 -g0',LDFLAGS=f'-L{sdk}/lib -L{deps} -Wl,-rpath,{sdk}/lib -Wl,-rpath,{deps}',DYLD_LIBRARY_PATH=str(sdk/'lib')+':'+str(deps),VULKAN_LIBS=f'-L{sdk}/lib -lvulkan',ac_cv_lib_soname_freetype='libfreetype.6.dylib',ac_cv_lib_soname_gnutls='libgnutls.30.dylib',ac_cv_lib_soname_vulkan='libvulkan.1.dylib',FREETYPE_CFLAGS='-I'+str(freetype[-1]),FREETYPE_LIBS=f'-L{deps} -lfreetype',GNUTLS_CFLAGS='-I'+str(gnutls[-1]),GNUTLS_LIBS=f'-L{deps} -lgnutls')
options=['../source/configure','--prefix=/nonexistent/ready-winecx-hosting-driver-only','--host=x86_64-apple-darwin','--build=x86_64-apple-darwin','--enable-win64','--enable-archs=x86_64','--disable-tests','--with-vulkan','--with-gnutls','--with-freetype','--without-x','--without-gstreamer','--without-dbus','--without-pulse','--without-alsa','--without-cups','--without-sane','--without-gphoto','--without-usb','--without-krb5','--without-oss','--without-sdl']
subprocess.run(options,cwd=build,env=env,check=True)
(a.output/'configure-report.json').write_text(json.dumps({'schema':1,'scope':'WineCX driver-only configuration; no full Wine build or install','source':str(a.source.resolve()),'build':str(build.resolve()),'options':options,'configSHA256':hashlib.sha256((build/'include/config.h').read_bytes()).hexdigest()},indent=2)+'\n')
