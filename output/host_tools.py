#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Passive capture and verified backup/restore of host files only."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import stat
import sys
import tempfile
import time

CHUNK = 64 * 1024
MANIFEST = 'manifest.json'


def open_read(path, ordinary_only=False):
    flags = os.O_RDONLY | os.O_NONBLOCK | os.O_NOCTTY
    fd = os.open(path, flags)
    mode = os.fstat(fd).st_mode
    if not (stat.S_ISREG(mode) or (not ordinary_only and stat.S_ISCHR(mode))):
        os.close(fd)
        raise ValueError('expected an ordinary file or explicit passive capture device')
    return fd


def capture(args):
    if not 0 < args.seconds <= 600 or not 1 <= args.max_bytes <= 64 * 1024 * 1024:
        raise ValueError('capture requires at most 600 seconds and 64 MiB')
    fd = os.dup(sys.stdin.fileno()) if args.input == '-' else open_read(args.input)
    try:
        total = 0
        digest = hashlib.sha256()
        deadline = time.monotonic() + args.seconds
        with os.fdopen(os.open(args.out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'wb') as out:
            while total < args.max_bytes:
                left = deadline - time.monotonic()
                if left <= 0 or not select.select([fd], [], [], left)[0]:
                    break
                try:
                    chunk = os.read(fd, min(CHUNK, args.max_bytes-total))
                except BlockingIOError:
                    continue
                if not chunk:
                    break
                out.write(chunk)
                digest.update(chunk)
                total += len(chunk)
    finally:
        os.close(fd)
    print(json.dumps({'bytes': total, 'sha256': digest.hexdigest()}))


def check_name(name):
    if name == MANIFEST or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,99}', name):
        raise ValueError('invalid backup file name')
    return name


def stream_file(source, target=None):
    h = hashlib.sha256()
    count = 0
    with os.fdopen(open_read(source, ordinary_only=True), 'rb') as stream:
        info = os.fstat(stream.fileno())
        while count < info.st_size:
            block = stream.read(min(CHUNK, info.st_size-count))
            if not block:
                raise ValueError('source was truncated during copy')
            h.update(block)
            if target is not None:
                target.write(block)
            count += len(block)
        end = os.fstat(stream.fileno())
        if (info.st_size, info.st_mtime_ns) != (end.st_size, end.st_mtime_ns):
            raise ValueError('source changed during copy')
    return {'bytes': count, 'sha256': h.hexdigest()}


def output_files(out, inputs, expected=None):
    if out.exists() or out.is_symlink():
        raise ValueError('output directory already exists')
    rows = {}
    # Stage and check every file before exposing the final output directory.
    with tempfile.TemporaryDirectory(prefix='.cas-host-', dir=out.parent) as directory:
        stage = Path(directory)
        for name, source in inputs.items():
            with (stage/name).open('xb') as target:
                rows[name] = stream_file(source, target)
            if expected is not None and rows[name] != expected[name]:
                raise ValueError(f'backup does not match manifest: {name}')
        if expected is None:
            with (stage/MANIFEST).open('x', encoding='utf-8') as target:
                json.dump({'version': 1, 'files': rows}, target, indent=2)
                target.write('\n')
        out.mkdir(mode=0o700)
        for item in stage.iterdir():
            # A link within the same filesystem commits the checked file without overwrite.
            os.link(item, out/item.name)
    print(f'{len(rows)} verified host file(s)')


def backup(args):
    if len(args.file) > 1000:
        raise ValueError('backup supports at most 1000 files')
    sources = {}
    for pair in args.file:
        name, sep, value = pair.partition('=')
        check_name(name)
        if not sep or not value or name in sources:
            raise ValueError('expected a unique NAME=FILE')
        sources[name] = Path(value)
    output_files(args.out, sources)


def restore(args):
    manifest = args.backup/MANIFEST
    with os.fdopen(open_read(manifest, ordinary_only=True), 'rb') as stream:
        content = stream.read(1024 * 1024 + 1)
    if len(content) > 1024 * 1024:
        raise ValueError('oversized backup manifest')
    data = json.loads(content)
    if not isinstance(data, dict) or type(data.get('version')) is not int or data['version'] != 1:
        raise ValueError('unsupported backup manifest')
    rows = data.get('files')
    if not isinstance(rows, dict) or not rows or len(rows) > 1000:
        raise ValueError('invalid manifest file table')
    for name, entry in rows.items():
        check_name(name)
        if not isinstance(entry, dict) or set(entry) != {'bytes', 'sha256'} or type(entry['bytes']) is not int or entry['bytes'] < 0 or not isinstance(entry['sha256'], str) or not re.fullmatch(r'[0-9a-f]{64}', entry['sha256']):
            raise ValueError('malformed manifest entry')
    output_files(args.out, {name: args.backup/name for name in rows}, rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='cmd', required=True)
    grab = commands.add_parser('capture')
    grab.add_argument('--input', default='-')
    grab.add_argument('--out', type=Path, required=True)
    grab.add_argument('--seconds', type=float, default=10)
    grab.add_argument('--max-bytes', type=int, default=1024 * 1024)
    save = commands.add_parser('backup')
    save.add_argument('--file', action='append', required=True, metavar='NAME=FILE')
    save.add_argument('--out', type=Path, required=True)
    load = commands.add_parser('restore')
    load.add_argument('--backup', type=Path, required=True)
    load.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    try:
        {'capture': capture, 'backup': backup, 'restore': restore}[args.cmd](args)
    except (OSError, ValueError) as error:
        print(f'host tool failed: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
