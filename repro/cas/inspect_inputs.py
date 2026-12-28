#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Read-only input checks for the cas boot reproduction notes."""

import argparse
from contextlib import contextmanager
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import zlib

BOOT_HEADER_SIZE = 1660
CAS_PAGE_SIZE = 4096
CPIO_HEADER_SIZE = 110
MAX_CPIO_NAME = 4096
CHUNK = 64 * 1024
MAX_COMPRESSED_RAMDISK = 128 * 1024 * 1024
MAX_RAMDISK = 96 * 1024 * 1024


class InputError(ValueError):
    pass


@contextmanager
def open_regular(path):
    flags = os.O_RDONLY | getattr(os, 'O_BINARY', 0) | getattr(os, 'O_NONBLOCK', 0)
    with os.fdopen(os.open(path, flags), 'rb') as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise InputError('expected a regular input file')
        yield stream, info.st_size


def read_exact(stream, size, label):
    data = stream.read(size)
    if len(data) != size:
        raise InputError(f'truncated {label}')
    return data


def hash_region(stream, offset, size):
    digest = hashlib.sha256()
    stream.seek(offset)
    while size:
        block = read_exact(stream, min(CHUNK, size), 'input region')
        digest.update(block)
        size -= len(block)
    return digest.hexdigest()


class SectionReader:
    def __init__(self, stream, offset, size):
        self.stream = stream
        self.remaining = size
        stream.seek(offset)

    def read(self, size=-1):
        size = self.remaining if size < 0 else min(size, self.remaining)
        data = read_exact(self.stream, size, 'compressed ramdisk')
        self.remaining -= len(data)
        return data


class BoundedRamdisk:
    def __init__(self, stream, limit):
        self.stream = stream
        self.limit = limit
        self.total = 0

    def read(self, size):
        # One extra byte distinguishes a stream ending at the limit from overflow.
        remaining = self.limit - self.total
        data = self.stream.read(min(size, remaining + 1))
        if len(data) > remaining:
            raise InputError('ramdisk exceeds uncompressed size limit')
        self.total += len(data)
        return data

    def skip(self, size):
        if size > self.limit - self.total:
            raise InputError('ramdisk exceeds uncompressed size limit')
        while size:
            data = read_exact(self, min(size, CHUNK), 'newc member or padding')
            size -= len(data)


def inspect_newc(stream, max_size):
    reader = BoundedRamdisk(stream, max_size)
    entries = 0
    while True:
        header = reader.read(CPIO_HEADER_SIZE)
        if not header:
            raise InputError('missing newc trailer')
        if len(header) != CPIO_HEADER_SIZE:
            raise InputError('truncated newc header')
        if header[:6] != b'070701' or not re.fullmatch(rb'[0-9a-fA-F]{104}', header[6:]):
            raise InputError('invalid or unsupported newc header')
        data_size = int(header[54:62], 16)
        name_size = int(header[94:102], 16)
        if not 1 < name_size <= MAX_CPIO_NAME:
            raise InputError('invalid newc name size')
        name = read_exact(reader, name_size, 'newc name')
        if not name.endswith(b'\0') or b'\0' in name[:-1]:
            raise InputError('invalid newc name terminator')
        reader.skip((-reader.total) % 4)
        if name == b'TRAILER!!!\0':
            if data_size:
                raise InputError('invalid newc trailer size')
            break
        reader.skip(data_size)
        reader.skip((-reader.total) % 4)
        entries += 1

    while True:
        block = reader.read(CHUNK)
        if not block:
            break
        if block.strip(b'\0'):
            raise InputError('non-padding data after newc trailer')
    return {'entries': entries, 'uncompressed_bytes': reader.total}


def fdt_total_size(stream, section):
    stream.seek(section['offset'])
    prefix = read_exact(stream, min(8, section['size']), 'DTB prefix')
    if not prefix.startswith(b'\xd0\x0d\xfe\xed'):
        return None
    if len(prefix) != 8:
        raise InputError('truncated FDT header')
    total_size = struct.unpack_from('>I', prefix, 4)[0]
    if not 40 <= total_size <= section['size']:
        raise InputError('FDT total size outside DTB section')
    return total_size


def inspect_boot(stream, file_size, max_ramdisk=MAX_RAMDISK):
    stream.seek(0)
    header = read_exact(stream, BOOT_HEADER_SIZE, 'boot header')
    if header[:8] != b'ANDROID!' or struct.unpack_from('<I', header, 40)[0] != 2:
        raise InputError('expected Android boot header version 2')
    page_size = struct.unpack_from('<I', header, 36)[0]
    second_size = struct.unpack_from('<I', header, 24)[0]
    recovery_dtbo_size = struct.unpack_from('<I', header, 1632)[0]
    header_size = struct.unpack_from('<I', header, 1644)[0]
    if page_size != CAS_PAGE_SIZE or second_size or recovery_dtbo_size or header_size != BOOT_HEADER_SIZE:
        raise InputError('unsupported cas boot layout')

    offset = page_size
    sections = {}
    for name, field in (('kernel', 8), ('ramdisk', 16), ('dtb', 1648)):
        size = struct.unpack_from('<I', header, field)[0]
        if size == 0 or offset + size > file_size:
            raise InputError(f'{name} section outside image')
        sections[name] = {'offset': offset, 'size': size}
        offset += (size + page_size - 1) // page_size * page_size

    ramdisk = sections['ramdisk']
    if ramdisk['size'] > MAX_COMPRESSED_RAMDISK:
        raise InputError('ramdisk exceeds compressed size limit')
    total_size = fdt_total_size(stream, sections['dtb'])
    with gzip.GzipFile(fileobj=SectionReader(stream, ramdisk['offset'], ramdisk['size']), mode='rb') as compressed:
        summary = inspect_newc(compressed, max_ramdisk)
    for section in sections.values():
        section['sha256'] = hash_region(stream, section['offset'], section['size'])
    return {
        'bootability_verified': False,
        'scope': 'structure-only',
        'image_bytes': file_size,
        'header_version': 2,
        'page_size': page_size,
        'sections': sections,
        'ramdisk': summary,
        'fdt_total_bytes': total_size,
    }


def expected_digest(value):
    if not re.fullmatch(r'[0-9a-fA-F]{64}', value):
        raise argparse.ArgumentTypeError('expected 64 hexadecimal SHA-256 digits')
    return value.lower()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    digest = commands.add_parser('sha256', help='hash an entire regular file')
    digest.add_argument('file', type=Path)
    digest.add_argument('--expect', type=expected_digest)
    boot = commands.add_parser('boot-v2', help='inspect a local cas boot image without extracting it')
    boot.add_argument('file', type=Path)
    args = parser.parse_args(argv)
    try:
        with open_regular(args.file) as (stream, size):
            if args.command == 'boot-v2':
                result = inspect_boot(stream, size)
            else:
                checksum = hash_region(stream, 0, size)
                result = {'bytes': size, 'sha256': checksum}
                if args.expect is not None:
                    result['matches_expected'] = checksum == args.expect
    except (InputError, gzip.BadGzipFile, EOFError, zlib.error) as error:
        print(f'inspection failed: {error}', file=sys.stderr)
        return 1
    except OSError as error:
        print(f'I/O error: {error.strerror or type(error).__name__}', file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2, sort_keys=True))
    return 1 if result.get('matches_expected') is False else 0


if __name__ == '__main__':
    raise SystemExit(main())
