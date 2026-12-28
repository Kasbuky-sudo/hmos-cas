#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Build selected cas runtime components from explicit local inputs."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
TARGETS = {
    'cas-init-overlay': 'generate hmos/overrides/init.cfg from a matching local config',
    'wlan-runtime': 'build the static AArch64 OHOS WLAN startup helper',
    'mtp-host': 'build the host MTP contract executable',
    'cas-boot': 'assemble a local Android boot v2 image from explicit inputs',
    'wifi-host-overlay': 'generate the selected cas Wi-Fi host init overlay',
    'refresh-probe': 'cross-build the AArch64 refresh-rate probe',
    'qrtr-ns': 'build the static upstream QRTR nameservice for OHOS',
}
EXTRA_TARGETS = {
    'cas-boot': ('cas_boot.py', 'build_boot'),
    'wifi-host-overlay': ('cas_wifi_hosts.py', 'build_wifi_hosts'),
    'refresh-probe': ('cas_components.py', 'build_refresh'),
    'qrtr-ns': ('cas_components.py', 'build_qrtr'),
}
WLAN_FIELDS = {
    'base_sha256': 'WL_BASE_SHA', 'kernel_sha256': 'WL_KERNEL_SHA',
    'config_sha256': 'WL_CONFIG_SHA', 'manifest_sha256': 'WL_MANIFEST_SHA',
    'firmware_root': 'WL_FWROOT', 'firmware_subdir': 'WL_FIRMWARE_SUBDIR',
    'config_primary': 'WL_CONFIG_PRIMARY', 'config_alias': 'WL_CONFIG_ALIAS',
    'control_node': 'WL_NODE', 'control_device_attribute': 'WL_NODE_DEV',
    'fs_ready_attribute': 'WL_FSREADY', 'manifest_path': 'WL_MANIFEST',
    'attempt_marker': 'WL_ONCE', 'interface_path': 'WL_INTERFACE_PATH',
    'config_bytes': 'WL_CONFIG_SIZE', 'firmware_entries': 'WL_FIRMWARE_COUNT',
}
RELATIVE_WLAN_PATHS = {'firmware_subdir', 'config_primary', 'config_alias'}


class BuildError(ValueError):
    pass


def json_bytes(value):
    return (json.dumps(value, ensure_ascii=False, indent=2) + '\n').encode('utf-8')


def read_json(path):
    if path is None or not path.is_file():
        raise BuildError('JSON input must be an existing regular file')
    with path.open('rb') as stream:
        data = stream.read(4 * 1024 * 1024 + 1)
    if len(data) > 4 * 1024 * 1024:
        raise BuildError('JSON input exceeds 4 MiB')
    obj = json.loads(data)
    if not isinstance(obj, dict):
        raise BuildError('expected a JSON object')
    return data, obj


def write_new(path, data):
    with path.open('xb') as stream:
        stream.write(data)


def required_file(path):
    if not path.is_file():
        raise BuildError(f'missing build input: {path}')
    return str(path)


def compiler(command):
    path = shutil.which(command)
    if not path:
        raise BuildError(f'compiler or linker not found: {command}')
    return path


def by_name(items, name):
    if not isinstance(items, list) or any(not isinstance(item, dict) for item in items):
        raise BuildError('expected a list of init config objects')
    matches = [item for item in items if item.get('name') == name]
    if len(matches) > 1:
        raise BuildError(f'ambiguous init config entry: {name}')
    return matches[0] if matches else None


def build_init_overlay(args, out):
    _, recipe = read_json(ROOT/'runtime/cas/init-overlay.json')
    raw, config = read_json(args.base_init)
    base_hash = hashlib.sha256(raw).hexdigest()
    if args.base_sha256 is not None and args.base_sha256.lower() != base_hash:
        raise BuildError('base init.cfg SHA-256 did not match')
    services, jobs = config.get('services'), config.get('jobs')
    service = by_name(services, recipe['service_name'])
    if service is None:
        if args.ime_service is None:
            raise BuildError('missing inputmethod_service; supply --ime-service from your matching base')
        _, service = read_json(args.ime_service)
        services.append(service)
    elif args.ime_service is not None:
        _, supplied = read_json(args.ime_service)
        if supplied != service:
            raise BuildError('supplied IME service conflicts with the existing entry')
    if (service.get('name'), service.get('path'), service.get('uid')) != (
        recipe['service_name'], recipe['service_path'], recipe['service_user'],
    ):
        raise BuildError('inputmethod_service does not match the selected cas interface')

    early = by_name(jobs, recipe['job_name'])
    if early is None or not isinstance(early.get('cmds'), list):
        raise BuildError('missing early-boot command list')
    wanted = recipe['mkdir_command'].split()
    found = 0
    for job in jobs:
        commands = job.get('cmds', [])
        if not isinstance(commands, list) or any(not isinstance(cmd, str) for cmd in commands):
            raise BuildError('init job command list is malformed')
        for cmd in commands:
            tokens = cmd.split()
            if len(tokens) >= 2 and tokens[:2] == ['mkdir', recipe['mkdir_path']]:
                if job is not early or tokens != wanted:
                    raise BuildError('conflicting IME directory initialization')
                found += 1
    if found > 1:
        raise BuildError('duplicate IME directory initialization')
    if not found:
        early['cmds'].append(recipe['mkdir_command'])

    out.mkdir()
    config_path = out/recipe['archive_path']
    config_path.parent.mkdir(parents=True)
    write_new(config_path, json_bytes(config))
    mounts = out/'first-stage-mounts.sh'
    write_new(mounts, (ROOT/'runtime/cas/first-stage-mounts.sh').read_bytes())
    return [config_path, mounts], {'base_init_sha256': base_hash}


def wlan_profile_header(path):
    _, profile = read_json(path)
    if set(profile) != set(WLAN_FIELDS):
        raise BuildError('WLAN profile keys must match profiles/cas-wlan.example.json')
    lines = ['/* Generated locally from the explicitly supplied WLAN profile. */']
    for key, macro in WLAN_FIELDS.items():
        value = profile[key]
        if key.endswith('_sha256'):
            if not isinstance(value, str) or not re.fullmatch(r'[0-9a-f]{64}', value):
                raise BuildError(f'{key} must be a lowercase SHA-256 digest')
            encoded = json.dumps(value)
        elif key in ('config_bytes', 'firmware_entries'):
            limit = 64 * 1024 * 1024 if key == 'config_bytes' else 256
            if type(value) is not int or not 1 <= value <= limit:
                raise BuildError(f'{key} must be an integer between 1 and {limit}')
            encoded = str(value)+'U'
        else:
            relative = key in RELATIVE_WLAN_PATHS
            if not isinstance(value, str) or len(value) > 240 or value.startswith('/') == relative:
                raise BuildError(f'{key} must be a clean {"relative" if relative else "absolute"} path')
            parts = (value if relative else value[1:]).split('/')
            if any(part in ('.', '..') or not re.fullmatch(r'[A-Za-z0-9._,+:-]+', part) for part in parts):
                raise BuildError(f'{key} contains an invalid path component')
            encoded = json.dumps(value)
        lines.append(f'#define {macro} {encoded}')
    if len(profile['firmware_root']) > 126 or profile['config_primary'] == profile['config_alias']:
        raise BuildError('WLAN profile has an overlong firmware root or duplicate config paths')
    return ('\n'.join(lines)+'\n').encode('ascii')


def check_static_aarch64(path):
    with path.open('rb') as f:
        header = f.read(64)
        if len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01' or struct.unpack_from('<H', header, 18)[0] != 183:
            raise BuildError('WLAN build did not produce a 64-bit little-endian AArch64 ELF')
        offset = struct.unpack_from('<Q', header, 32)[0]
        width, count = struct.unpack_from('<HH', header, 54)
        if width != 56 or not count or offset < 64 or offset + width*count > path.stat().st_size:
            raise BuildError('invalid WLAN ELF program table')
        f.seek(offset)
        for _ in range(count):
            if struct.unpack_from('<I', f.read(width))[0] in (2, 3):
                raise BuildError('WLAN output is not statically linked')


def build_wlan(args, out):
    header = wlan_profile_header(args.wlan_profile)
    if args.sdk is None:
        raise BuildError('wlan-runtime requires --sdk pointing to a local OHOS native SDK')
    if not re.fullmatch(r'\d+(?:\.\d+){1,3}', args.resource_version):
        raise BuildError('invalid compiler resource version')
    cc, lld = compiler(args.clang), compiler(args.lld)
    sdk = args.sdk.resolve()
    sysroot = sdk/'sysroot'
    resources = sdk/'llvm/lib/clang'/args.resource_version
    libs = sysroot/'usr/lib/aarch64-linux-ohos'
    runtime = resources/'lib/aarch64-linux-ohos'
    startup = [required_file(libs/name) for name in ('crt1.o', 'crti.o')]
    crtbegin = required_file(runtime/'clang_rt.crtbegin.o')
    crtend = required_file(runtime/'clang_rt.crtend.o')
    crtn = required_file(libs/'crtn.o')
    libc = required_file(libs/'libc.a')
    builtins = required_file(runtime/'libclang_rt.builtins.a')
    required_file(sysroot/'usr/include/stdio.h')
    source = required_file(ROOT/'compat/wlan/cas_wlan_start.c')
    out.mkdir()
    write_new(out/'cas_wlan_profile.h', header)
    obj, binary = out/'cas_wlan_start.o', out/'cas_wlan_start'
    base = [cc, '--target=aarch64-linux-ohos', f'--sysroot={sysroot}', f'-resource-dir={resources}']
    subprocess.run(base + ['-std=c11', '-Os', '-fno-pie', '-fstack-protector-strong', '-Wall', '-Wextra',
                           '-I', str(out), '-c', source, '-o', str(obj)], cwd=out, check=True)
    subprocess.run(base + ['-fuse-ld=lld', f'--ld-path={lld}', '-static', '-nostdlib',
                           '-Wl,-e,_start', '-Wl,-z,noexecstack', *startup, crtbegin, str(obj),
                           '-Wl,--start-group', libc, builtins, '-Wl,--end-group', crtend, crtn,
                           '-o', str(binary)], cwd=out, check=True)
    check_static_aarch64(binary)
    return [binary], {'architecture': 'aarch64-linux-ohos', 'linkage': 'static'}


def build_mtp(args, out):
    cxx = compiler(args.cxx)
    source = ROOT/'adaptation/mtp'
    files = [required_file(source/name) for name in ('mtp_char_contract.cpp', 'mtp_char_contract_tests.cpp')]
    required_file(source/'mtp_char_contract.h')
    out.mkdir()
    binary = out/'mtp_contract_tests'
    subprocess.run([cxx, '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Wpedantic', '-I', str(source),
                    *files, '-o', str(binary)], cwd=out, check=True)
    if args.run_mtp_tests:
        scratch = out/'scratch'
        scratch.mkdir()
        subprocess.run([str(binary), '--scratch', str(scratch)], cwd=out, check=True)
    return [binary], {'host_tests_run': args.run_mtp_tests}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('targets', nargs='*', metavar='TARGET')
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--out', type=Path)
    parser.add_argument('--base-init', type=Path)
    parser.add_argument('--base-sha256')
    parser.add_argument('--ime-service', type=Path)
    parser.add_argument('--wlan-profile', type=Path)
    parser.add_argument('--sdk', type=Path)
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--lld', default='ld.lld')
    parser.add_argument('--resource-version', default='15.0.4')
    parser.add_argument('--cxx', default='c++')
    parser.add_argument('--run-mtp-tests', action='store_true')
    parser.add_argument('--clangxx', default='clang++')
    parser.add_argument('--boot-base-init-sha256')
    for name in ('mkbootimg', 'boot-layout', 'boot-kernel', 'boot-ramdisk', 'boot-dtb', 'boot-overlay',
                 'wifi-lock', 'wifi-hosts-cfg', 'wifi-legacy-hal', 'wifi-hcb', 'wifi-system-root',
                 'wifi-vendor-root', 'refresh-cpp-config', 'refresh-typed', 'refresh-cutils',
                 'refresh-donor-libs'):
        parser.add_argument('--'+name, type=Path)
    args = parser.parse_args(argv)
    if args.list:
        for name, detail in TARGETS.items():
            print(f'{name}: {detail}')
        return 0
    if not args.targets or not args.out:
        parser.error('supply a target and --out, or use --list')
    if set(args.targets)-TARGETS.keys() or len(args.targets) != len(set(args.targets)):
        parser.error('unknown or duplicate target; use --list')
    builders = {'cas-init-overlay': build_init_overlay, 'wlan-runtime': build_wlan, 'mtp-host': build_mtp}
    try:
        out_root = args.out.resolve()
        out_root.mkdir(parents=True, exist_ok=True)
        for target in args.targets:
            out = out_root/target
            if target in EXTRA_TARGETS:
                module, name = EXTRA_TARGETS[target]
                builders[target] = runpy.run_path(str(ROOT/'tools'/module))[name]
            files, metadata = builders[target](args, out)
            report = {'target': target, 'outputs': [{'path': p.relative_to(out).as_posix(),
                       'sha256': hashlib.sha256(p.read_bytes()).hexdigest()} for p in files], **metadata}
            write_new(out/'build-report.json', json_bytes(report))
            for output in report['outputs']:
                print(f'{target}: {output["path"]} {output["sha256"]}')
    except (ValueError, OSError, EOFError, zlib.error, subprocess.CalledProcessError) as error:
        print(f'build failed: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
