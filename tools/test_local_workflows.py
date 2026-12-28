#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Exercise the offline workflows with synthetic data only."""

import argparse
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

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT/'tools/build_current.py'
HOST = ROOT/'output/host_tools.py'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def store(root, name, value):
    path = root/name
    path.write_bytes(value if isinstance(value, bytes) else json.dumps(value).encode())
    return path


def run(script, command, status=0, stdin=None):
    result = subprocess.run([sys.executable, '-I', '-B', str(script), *map(str, command)],
                            input=stdin, capture_output=True, timeout=40, check=False)
    if result.returncode != status:
        raise AssertionError(result.stderr.decode(errors='replace'))


def pad(data, align):
    return data + b'\0' * (-len(data) % align)


def member(name, data):
    name += b'\0'
    fields = [0, 0o100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0]
    return pad(b'070701'+b''.join(f'{n:08x}'.encode() for n in fields)+name, 4)+pad(data, 4)


def check_boot(root, mkbootimg):
    initial = b'{"jobs":[],"services":[]}'
    overlay = store(root, 'override.cfg', {'jobs': [{'name': 'fixture', 'cmds': []}], 'services': []})
    raw = member(b'hmos/overrides/init.cfg', initial)+member(b'untouched', b'fixture')+member(b'TRAILER!!!', b'')
    files = {'kernel': b'k'*4097, 'dtb': struct.pack('>II', 0xd00dfeed, 40)+b'\0'*32,
             'ramdisk': gzip.compress(raw, mtime=0)}
    layout = {'header_version': 2, 'page_size': 4096, 'base': 0, 'kernel_offset': 32768,
              'ramdisk_offset': 16777216, 'tags_offset': 256, 'dtb_offset': 33554432,
              'board': 'fixture', 'cmdline': '', 'os_version': '0.0.0', 'os_patch_level': '2026-01',
              'sha256': {key: sha(value) for key, value in files.items()}}
    options = ['cas-boot', '--mkbootimg', mkbootimg, '--boot-layout', store(root,'layout.json',layout),
               '--boot-overlay', overlay, '--boot-base-init-sha256', sha(initial)]
    for key, value in files.items():
        options += ['--boot-'+key, store(root, key, value)]
    for name in ('boot-first', 'boot-second'):
        run(BUILD, options+['--out',root/name])
    image = (root/'boot-first/cas-boot/boot.img').read_bytes()
    assert image == (root/'boot-second/cas-boot/boot.img').read_bytes()
    inspect = runpy.run_path(str(ROOT/'repro/cas/inspect_inputs.py'))['inspect_boot']
    report = inspect(io.BytesIO(image),len(image))
    span = report['sections']['ramdisk']
    actual = gzip.decompress(image[span['offset']:span['offset']+span['size']])
    assert actual == member(b'hmos/overrides/init.cfg', overlay.read_bytes())+member(b'untouched',b'fixture')+member(b'TRAILER!!!',b'')
    assert report['sections']['kernel']['sha256'] == sha(files['kernel'])
    assert report['sections']['dtb']['sha256'] == sha(files['dtb'])
    run(BUILD, options+['--boot-base-init-sha256','0'*64,'--out',root/'boot-reject'], status=1)
    assert not (root/'boot-reject/cas-boot/boot.img').exists()
    print('boot: two identical v2 images, exact overlay and remaining entries, refusal on wrong base digest')


def text(value):
    return value.encode() + b'\0'


def term(name, value):
    field = b'\x14'+text(value) if isinstance(value,str) else b'\x10'+bytes([value])
    return b'\x02'+text(name)+field


def node(name, content):
    return b'\x01'+text(name)+struct.pack('<I',len(content))+content


def check_wifi(root):
    prep = [f'mkdir /data/fixture{i}' for i in range(5)]
    old = {'name':'wifi_hal_service','path':['/system/bin/wifi_hal_service'],'uid':'wifi'}
    wifi = {'name':'wifi_host','path':['/vendor/bin/hdf_devhost','-i','15','-n','wifi_host'],
            'uid':'wifi_host','gid':['wifi_host','wifi_group']}
    wpa = {'name':'wpa_host','path':['/vendor/bin/hdf_devhost','-i','16','-n','wpa_host'],
           'uid':'wifi','gid':['wifi','wifi_group','wifi_host'],'ondemand':True,
           'permission':['ohos.permission.ACCESS_CERT_MANAGER','ohos.permission.ACCESS_SYSTEM_APP_CERT']}
    jobs = [{'name':'early-boot','cmds':['test fixture']+prep},{'name':'post-fs','cmds':['start wifi_hal_service']}]
    base={'services':[{'name':'wifi_manager_service','ondemand':True},old]+[{'name':f's{i}'} for i in range(31)],
          'jobs':jobs+[{'name':f'j{i}','cmds':[]} for i in range(31)]}
    hosts = [f'fixture{i}' for i in range(15)]+['wifi_host','wpa_host']
    hcb_body = node('root', node('manager', term('match_attr','hdf_manager')+b''.join(
        node(name,term('hostName',name)+term('priority',0)) for name in hosts)))
    hcb = struct.pack('<IIIIi',0xa00aa00a,0,7,0,len(hcb_body))+hcb_body
    files={'base_init':store(root,'wifi-base.cfg',base),
           'hdf_devhost_cfg':store(root,'wifi-hosts.cfg',{'services':[wifi,wpa]}),
           'wifi_hal_cfg':store(root,'old-hal.cfg',{'services':[old],'jobs':[{'name':'early-boot','cmds':prep},jobs[1]]}),
           'hdf_default_hcb':store(root,'wifi.hcb',hcb)}
    for name in ('system','vendor'):
        (root/name/'bin').mkdir(parents=True)
    # Header-only fixture; no code is mapped or executed.
    elf=bytearray(64); elf[:6]=b'\x7fELF\x02\x01'; struct.pack_into('<H',elf,18,183)
    files['hdf_devhost']=store(root,'vendor/bin/hdf_devhost',bytes(elf))
    lock=store(root,'wifi.lock',{'sha256':{name:sha(path.read_bytes()) for name,path in files.items()}})
    opts=['wifi-host-overlay','--wifi-lock',lock,'--base-init',files['base_init'],
          '--wifi-hosts-cfg',files['hdf_devhost_cfg'],'--wifi-legacy-hal',files['wifi_hal_cfg'],
          '--wifi-hcb',files['hdf_default_hcb'],'--wifi-system-root',root/'system','--wifi-vendor-root',root/'vendor']
    run(BUILD,opts+['--out',root/'wifi-out'])
    config=json.loads((root/'wifi-out/wifi-host-overlay/hmos/overrides/init.cfg').read_bytes())
    assert config['services']==[base['services'][0],wifi,wpa]+base['services'][2:]
    assert config['jobs'][0]['cmds']==['test fixture'] and config['jobs'][1]['cmds']==prep
    assert config['jobs'][2:]==base['jobs'][2:] and files['hdf_default_hcb'].read_bytes()==hcb
    store(root,'system/bin/wifi_hal_service',b'fixture')
    run(BUILD,opts+['--out',root/'wifi-reject'],status=1)
    assert not (root/'wifi-reject/wifi-host-overlay').exists()
    print('Wi-Fi: expected hosts and jobs only; HCB unchanged; refusal when the old executable is present')


def check_host(root):
    original=store(root,'sample',b'01234567')
    run(HOST,['capture','--out',root/'capture','--max-bytes',3],stdin=b'example')
    assert (root/'capture').read_bytes()==b'exa'
    run(HOST,['backup','--file',f'sample={original}','--out',root/'backup'])
    run(HOST,['restore','--backup',root/'backup','--out',root/'restore'])
    assert (root/'restore/sample').read_bytes()==original.read_bytes()
    store(root,'backup/sample',b'changed')
    run(HOST,['restore','--backup',root/'backup','--out',root/'reject'],status=1)
    assert not (root/'reject').exists()
    print('Host: bounded passive capture, verified restore, refusal after backup changes')


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mkbootimg',type=Path,required=True)
    args=parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='cas-workflows-') as directory:
        root=Path(directory)
        check_boot(root,args.mkbootimg.resolve())
        check_wifi(root)
        check_host(root)
