#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Assemble a cas boot-v2 image from independently supplied local inputs."""

import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import runpy
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MAX_IMAGE = 128 * 1024 * 1024
MAX_RAW = 96 * 1024 * 1024
MAX_CONFIG = 4 * 1024 * 1024
OVERLAY_NAME = b'hmos/overrides/init.cfg'
ADDRESS_FIELDS = ('base', 'kernel_offset', 'ramdisk_offset', 'tags_offset', 'dtb_offset')


def read_regular(path, label, limit):
    if path is None or not path.is_file():
        raise ValueError(f'{label} must be an existing regular file')
    with path.open('rb') as stream:
        data = stream.read(limit + 1)
    if not data or len(data) > limit:
        raise ValueError(f'{label} is empty or too large')
    return data


def digest(data):
    return hashlib.sha256(data).hexdigest()


def parse_layout(path):
    layout = json.loads(read_regular(path, 'boot layout', 16384))
    required = {'header_version', 'page_size', 'board', 'cmdline', 'os_version',
                'os_patch_level', 'sha256', *ADDRESS_FIELDS}
    if not isinstance(layout, dict) or set(layout) != required:
        raise ValueError('boot layout keys must match profiles/cas-boot.example.json')
    if layout['header_version'] != 2 or layout['page_size'] != 4096:
        raise ValueError('cas assembly requires boot header v2 and 4096-byte pages')
    for name in ADDRESS_FIELDS:
        value = layout[name]
        if type(value) is not int or not 0 <= value <= 0xffffffff:
            raise ValueError(f'{name} must be an explicit unsigned 32-bit integer')
    for name in ('kernel_offset', 'ramdisk_offset', 'tags_offset'):
        if layout['base'] + layout[name] > 0xffffffff:
            raise ValueError(f'{name} overflows the v2 address field')
    for name, length in (('board', 15), ('cmdline', 1535)):
        value = layout[name]
        if not isinstance(value, str) or len(value) > length or not re.fullmatch(r'[ -~]*', value):
            raise ValueError(f'{name} must be printable ASCII and at most {length} bytes')
    for name, pattern in (('os_version', r'\d{1,3}\.\d{1,3}\.\d{1,3}'),
                          ('os_patch_level', r'\d{4}-\d{2}(?:-\d{2})?')):
        if not isinstance(layout[name], str) or not re.fullmatch(pattern, layout[name]):
            raise ValueError(f'{name} must be supplied in the AOSP format')
    pins = layout['sha256']
    if not isinstance(pins, dict) or set(pins) != {'kernel', 'ramdisk', 'dtb'} or any(
        not isinstance(s, str) or not re.fullmatch(r'[0-9a-f]{64}', s) for s in pins.values()
    ):
        raise ValueError('kernel, ramdisk and DTB need explicit lowercase SHA-256 digests')
    return layout


def replace_override(raw, overlay, expected):
    if not re.fullmatch(r'[0-9a-f]{64}', expected or ''):
        raise ValueError('the existing init.cfg needs an explicit SHA-256 digest')
    document = json.loads(overlay)
    if not isinstance(document, dict) or any(not isinstance(document.get(k), list) for k in ('jobs', 'services')):
        raise ValueError('overlay must be an init.cfg object with jobs and services')
    matches = []
    pos = 0
    # inspect_newc has already checked record lengths before this walk.
    while True:
        header = raw[pos:pos+110]
        size = int(header[54:62], 16)
        name_size = int(header[94:102], 16)
        name = raw[pos+110:pos+110+name_size-1]
        body = (pos+110+name_size+3) & ~3
        end = (body+size+3) & ~3
        if name == b'TRAILER!!!':
            break
        if name in (OVERLAY_NAME, b'./'+OVERLAY_NAME):
            if not stat.S_ISREG(int(header[14:22], 16)) or digest(raw[body:body+size]) != expected:
                raise ValueError('existing ramdisk init.cfg type or digest differs')
            if int(header[38:46], 16) != 1:
                raise ValueError('existing ramdisk init.cfg must not have hard links')
            matches.append((pos, body, end))
        pos = end
    if len(matches) != 1:
        raise ValueError('ramdisk must have exactly one hmos/overrides/init.cfg entry')
    pos, body, end = matches[0]
    return (raw[:pos+54] + f'{len(overlay):08x}'.encode('ascii') + raw[pos+62:body]
            + overlay + b'\0' * (-len(overlay) % 4) + raw[end:])


def build_boot(args, out):
    if args.mkbootimg is None or not args.mkbootimg.is_file():
        raise ValueError('cas-boot requires a trusted local AOSP mkbootimg.py')
    if (args.boot_overlay is None) != (args.boot_base_init_sha256 is None):
        raise ValueError('supply --boot-overlay and --boot-base-init-sha256 together')
    layout = parse_layout(args.boot_layout)
    paths = {'kernel': args.boot_kernel, 'ramdisk': args.boot_ramdisk, 'dtb': args.boot_dtb}
    inspect = runpy.run_path(str(ROOT/'repro/cas/inspect_inputs.py'))
    with tempfile.TemporaryDirectory(prefix='cas-boot-', dir=out.parent) as directory:
        stage = Path(directory)
        for key, path in paths.items():
            data = read_regular(path, key, MAX_IMAGE)
            if digest(data) != layout['sha256'][key]:
                raise ValueError(f'{key} SHA-256 differs from the layout')
            (stage/key).write_bytes(data)
        with gzip.open(stage/'ramdisk', 'rb') as stream:
            raw = stream.read(MAX_RAW + 1)
        if len(raw) > MAX_RAW:
            raise ValueError('ramdisk exceeds uncompressed size limit')
        inspect['inspect_newc'](io.BytesIO(raw), MAX_RAW)
        if args.boot_overlay is not None:
            updated = replace_override(raw, read_regular(args.boot_overlay, 'init.cfg overlay', MAX_CONFIG),
                                       args.boot_base_init_sha256)
            inspect['inspect_newc'](io.BytesIO(updated), MAX_RAW)
            with (stage/'ramdisk').open('wb') as stream:
                with gzip.GzipFile(filename='', fileobj=stream, mode='wb', mtime=0) as compressed:
                    compressed.write(updated)

        command = [sys.executable, '-I', '-B', str(args.mkbootimg.resolve()),
                   '--header_version', '2', '--pagesize', '4096',
                   '--kernel', 'kernel', '--ramdisk', 'ramdisk', '--dtb', 'dtb', '--output', 'boot.img']
        command.extend(f'--{name}={layout[name]}' for name in (*ADDRESS_FIELDS, 'board',
                                                              'cmdline', 'os_version', 'os_patch_level'))
        subprocess.run(command, cwd=stage, check=True)
        image = read_regular(stage/'boot.img', 'assembled boot image', MAX_IMAGE)
        report = inspect['inspect_boot'](io.BytesIO(image), len(image))
        for name in paths:
            if report['sections'][name]['sha256'] != digest((stage/name).read_bytes()):
                raise ValueError(f'assembled {name} differs from the supplied payload')
        out.mkdir()
        artifact = out/'boot.img'
        with artifact.open('xb') as stream:
            stream.write(image)
    return [artifact], {'overlay_applied': args.boot_overlay is not None, 'bootability_verified': False}
