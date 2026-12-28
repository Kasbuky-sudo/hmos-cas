#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Compile selected cas-compatible components with a local OHOS SDK."""

from pathlib import Path
import re
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ARCH = 'aarch64-linux-ohos'


def tool(name):
    path = shutil.which(name)
    if not path:
        raise ValueError(f'missing compiler or linker: {name}')
    return path


def local(path):
    if path is None or not path.is_file():
        raise ValueError(f'missing component input: {path}')
    return str(path.resolve())


def sdk_paths(args):
    if args.sdk is None or not re.fullmatch(r'\d+(?:\.\d+){1,3}', args.resource_version):
        raise ValueError('a local SDK and valid compiler resource version are required')
    sdk = args.sdk.resolve()
    sysroot = sdk/'sysroot'
    resources = sdk/'llvm/lib/clang'/args.resource_version
    if not sysroot.is_dir() or not resources.is_dir():
        raise ValueError('SDK sysroot or compiler resources missing')
    options = ['--target='+ARCH, '--sysroot='+str(sysroot), '-resource-dir='+str(resources)]
    return sdk, sysroot, resources, options


def static_elf(path):
    with path.open('rb') as stream:
        header = stream.read(64)
        if len(header) != 64 or header[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', header, 18)[0] != 183:
            raise ValueError('expected an AArch64 ELF')
        offset = struct.unpack_from('<Q', header, 32)[0]
        width, count = struct.unpack_from('<HH', header, 54)
        if width != 56 or not count or offset + width*count > path.stat().st_size:
            raise ValueError('invalid ELF program table')
        stream.seek(offset)
        if any(struct.unpack_from('<I', stream.read(width))[0] in (2, 3) for _ in range(count)):
            raise ValueError('expected static QRTR output')


def build_qrtr(args, out):
    _, sysroot, resources, base = sdk_paths(args)
    cc, lld = tool(args.clang), tool(args.lld)
    src = ROOT/'compat/qrtr'
    libc = sysroot/'usr/lib'/ARCH
    runtime = resources/'lib'/ARCH
    start = [local(libc/'crt1.o'), local(libc/'crti.o'), local(runtime/'clang_rt.crtbegin.o')]
    libs = [local(libc/'libc.a'), local(runtime/'libclang_rt.builtins.a')]
    end = [local(runtime/'clang_rt.crtend.o'), local(libc/'crtn.o')]
    sources = [src/'src'/f'{name}.c' for name in ('ns', 'addr', 'hash', 'map', 'util', 'waiter')] + [src/'lib/logging.c']
    shim = local(src/'ohos_socket.h')
    options = base + ['-D_GNU_SOURCE', '-std=gnu11', '-Os', '-fno-pie',
                      '-include', shim, '-I'+str(src/'include'), '-I'+str(src/'src')]
    out.mkdir()
    objects = []
    for source in sources:
        obj = out/f'{source.stem}.o'
        subprocess.run([cc, *options, '-c', local(source), '-o', str(obj)], cwd=out, check=True)
        objects.append(str(obj))
    artifact = out/'qrtr-ns'
    subprocess.run([cc, *base, '-fuse-ld=lld', '--ld-path='+lld, '-static', '-nostdlib',
                    '-Wl,-e,_start', '-Wl,-z,noexecstack', *start, *objects,
                    '-Wl,--start-group', *libs, '-Wl,--end-group', *end, '-o', str(artifact)], cwd=out, check=True)
    static_elf(artifact)
    return [artifact], {'architecture': ARCH, 'linkage': 'static', 'daemon_started': False}


def inspect_refresh(path):
    with path.open('rb') as stream:
        header = stream.read(64)
        if len(header) != 64 or header[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<HH', header, 16) != (3, 183):
            raise ValueError('expected an AArch64 PIE refresh probe')
        at = struct.unpack_from('<Q', header, 32)[0]
        width, count = struct.unpack_from('<HH', header, 54)
        if width != 56 or not count or at+width*count > path.stat().st_size:
            raise ValueError('invalid refresh ELF program table')
        stream.seek(at)
        entries = [struct.unpack('<IIQQQQQQ', stream.read(width)) for _ in range(count)]
        dynamic = [item for item in entries if item[0] == 2]
        if len(dynamic) != 1 or not any(item[0] == 3 for item in entries):
            raise ValueError('missing dynamic program metadata')
        _, _, offset, _, _, size, _, _ = dynamic[0]
        if size % 16 or offset+size > path.stat().st_size:
            raise ValueError('invalid dynamic section')
        stream.seek(offset)
        for _ in range(size//16):
            tag, _ = struct.unpack('<QQ', stream.read(16))
            if tag == 0:
                break
            if tag in (15, 29):
                raise ValueError('refresh probe must not embed RPATH or RUNPATH')


def build_refresh(args, out):
    sdk, _, _, base = sdk_paths(args)
    cc, lld = tool(args.clangxx), tool(args.lld)
    dirs = (args.refresh_typed, args.refresh_cutils, args.refresh_donor_libs)
    if any(path is None or not path.is_dir() for path in dirs):
        raise ValueError('supply matching Rosen/c_utils header directories and a local donor library directory')
    typed, cutils, donor = [p.resolve() for p in dirs]
    local(typed/'rs_screen_mode_info.h')
    local(typed/'common/rs_macros.h')
    for name in ('parcel.h', 'refbase.h', 'flat_obj.h', 'nocopyable.h'):
        local(cutils/name)
    abi = local(args.refresh_cpp_config)
    cpp = sdk/'llvm/include/c++/v1'
    local(cpp/'vector')
    libraries = [local(donor/name) for name in ('librender_service_base.z.so', 'libutils.z.so', 'libc++.so')]
    source = local(ROOT/'compat/display/native_refresh_probe_cas.cpp')
    common = [cc, *base, '-nostdinc++', '-isystem', str(cpp), '-std=c++17', '-O2',
              '-fno-exceptions', '-fno-rtti', '-nostdlib++', '-fPIE', '-include', abi,
              '-I'+str(typed), '-I'+str(cutils)]
    out.mkdir()
    obj, artifact = out/'refresh.o', out/'native_refresh_probe_cas'
    subprocess.run(common + ['-c', source, '-o', str(obj)], cwd=out, check=True)
    subprocess.run(common + ['-pie', '-fuse-ld=lld', '--ld-path='+lld, '-Wl,-z,defs',
                             '-Wl,--allow-shlib-undefined', str(obj), *libraries, '-o', str(artifact)],
                   cwd=out, check=True)
    inspect_refresh(artifact)
    return [artifact], {'architecture': ARCH, 'linkage': 'PIE', 'device_executed': False}
