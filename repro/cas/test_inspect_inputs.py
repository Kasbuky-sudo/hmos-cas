#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Synthetic fixtures; no candidate images or devices are needed."""

import gzip
import hashlib
import io
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(__file__).with_name('inspect_inputs.py')
INSPECT = runpy.run_path(str(TOOL))


def pad(data, alignment):
    return data + b'\0' * (-len(data) % alignment)


def cpio_member(name, body=b''):
    name += b'\0'
    fields = (0, 0o100644, 0, 0, 1, 0, len(body), 0, 0, 0, 0, len(name), 0)
    header = b'070701' + b''.join(f'{field:08x}'.encode('ascii') for field in fields)
    return pad(header + name, 4) + pad(body, 4)


def image(kernel=b'synthetic-kernel', ramdisk=None, dtb=None):
    if ramdisk is None:
        ramdisk = gzip.compress(cpio_member(b'example', b'test') + cpio_member(b'TRAILER!!!'), mtime=0)
    if dtb is None:
        dtb = struct.pack('>II', 0xd00dfeed, 40) + b'\0' * 32
    header = bytearray(1660)
    header[:8] = b'ANDROID!'
    for field, value in ((8, len(kernel)), (16, len(ramdisk)), (36, 4096), (40, 2), (1644, 1660), (1648, len(dtb))):
        struct.pack_into('<I', header, field, value)
    return pad(bytes(header), 4096) + pad(kernel, 4096) + pad(ramdisk, 4096) + dtb


class InspectInputsTests(unittest.TestCase):
    def inspect(self, data, **kwargs):
        return INSPECT['inspect_boot'](io.BytesIO(data), len(data), **kwargs)

    def test_boot_sections(self):
        kernel = b'kernel fixture'
        report = self.inspect(image(kernel=kernel))
        self.assertFalse(report['bootability_verified'])
        self.assertEqual(report['page_size'], 4096)
        self.assertEqual(report['sections']['kernel']['offset'], 4096)
        self.assertEqual(report['sections']['kernel']['sha256'], hashlib.sha256(kernel).hexdigest())
        self.assertEqual(report['sections']['dtb']['offset'], 12288)
        self.assertEqual(report['fdt_total_bytes'], 40)
        self.assertEqual(report['ramdisk']['entries'], 1)

    def test_truncated_header(self):
        with self.assertRaisesRegex(INSPECT['InputError'], 'truncated boot header'):
            self.inspect(image()[:1659])

    def test_truncated_dtb_section(self):
        with self.assertRaisesRegex(INSPECT['InputError'], 'dtb section outside image'):
            self.inspect(image()[:-1])

    def test_fdt_length_outside_declared_section(self):
        dtb = struct.pack('>II', 0xd00dfeed, 4097) + b'\0' * 32
        with self.assertRaisesRegex(INSPECT['InputError'], 'FDT total size'):
            self.inspect(image(dtb=dtb))

    def test_decompression_limit(self):
        ramdisk = gzip.compress(cpio_member(b'example', b'0' * 4096) + cpio_member(b'TRAILER!!!'), mtime=0)
        with self.assertRaisesRegex(INSPECT['InputError'], 'uncompressed size limit'):
            self.inspect(image(ramdisk=ramdisk), max_ramdisk=320)

    def test_missing_trailer(self):
        ramdisk = gzip.compress(cpio_member(b'example', b'data'), mtime=0)
        with self.assertRaisesRegex(INSPECT['InputError'], 'missing newc trailer'):
            self.inspect(image(ramdisk=ramdisk))

    def test_truncated_gzip_does_not_read_dtb(self):
        ramdisk = gzip.compress(cpio_member(b'TRAILER!!!'), mtime=0)[:-4]
        with self.assertRaises(EOFError):
            self.inspect(image(ramdisk=ramdisk))

    def test_cli_sha256_and_mismatch(self):
        payload = b'fixture bytes'
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'fixture.bin'
            path.write_bytes(payload)
            command = [sys.executable, '-I', '-B', str(TOOL), 'sha256', str(path), '--expect']
            for expected, code in ((hashlib.sha256(payload).hexdigest(), 0), ('0' * 64, 1)):
                result = subprocess.run(command + [expected], capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, code, result.stderr)
                self.assertEqual(json.loads(result.stdout)['matches_expected'], code == 0)


if __name__ == '__main__':
    unittest.main()
