#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Build the selected cas Wi-Fi host overlay using pinned local donor inputs."""

import copy
import hashlib
import json
import re
import struct

HOST_IDS = {'wifi_host': 15, 'wpa_host': 16}
PINS = {'base_init', 'hdf_devhost_cfg', 'hdf_default_hcb', 'wifi_hal_cfg', 'hdf_devhost'}


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def read_file(path, maximum):
    require(path is not None and path.is_file(), 'missing local Wi-Fi input')
    with path.open('rb') as stream:
        data = stream.read(maximum + 1)
    require(0 < len(data) <= maximum, 'empty or oversized Wi-Fi input')
    return data


def pinned(path, name, pins, limit):
    data = read_file(path, limit)
    require(hashlib.sha256(data).hexdigest() == pins[name], f'{name} SHA-256 differs from the supplied lock')
    return data


def key_index(items):
    require(isinstance(items, list), 'expected a list of named init entries')
    found = {}
    for item in items:
        require(isinstance(item, dict) and isinstance(item.get('name'), str), 'malformed named init entry')
        name = item['name']
        require(name not in found, f'duplicate init entry: {name}')
        found[name] = item
    return found


class HcbReader:
    def __init__(self, data):
        require(20 <= len(data) <= 1024 * 1024, 'bad HCB size')
        magic, major, minor, check, size = struct.unpack_from('<IIIIi', data)
        require((magic, major, minor, check) == (0xa00aa00a, 0, 7, 0), 'expected HCB 0.7')
        require(abs(size) == len(data)-20, 'HCB body size differs')
        self.data, self.pos, self.aligned = data, 20, size < 0
        self.objects = 0

    def integer(self, width):
        size = max(width, 4) if self.aligned else width
        end = self.pos + size
        require(end <= len(self.data), 'truncated HCB integer')
        value = int.from_bytes(self.data[self.pos:end], 'little')
        self.pos = end
        require(value < 1 << (width*8), 'HCB integer exceeds its declared width')
        return value

    def text(self):
        end = self.data.find(b'\0', self.pos, min(len(self.data), self.pos+4096))
        require(end >= 0, 'unterminated HCB string')
        value = self.data[self.pos:end].decode('utf-8')
        width = end-self.pos+1
        self.pos += (width+3) & ~3 if self.aligned else width
        require(self.pos <= len(self.data), 'truncated HCB string padding')
        return value

    def item(self, depth=0):
        self.objects += 1
        require(depth < 64 and self.objects <= 150000, 'HCB exceeds structure budget')
        code = self.integer(1)
        if code == 1:
            name, size = self.text(), self.integer(4)
            end = self.pos + size
            require(end <= len(self.data), 'HCB node exceeds input')
            attrs, children = {}, []
            while self.pos < end:
                kind, child = self.item(depth+1)
                if kind == 'node':
                    children.append(child)
                else:
                    require(kind == 'term' and child[0] not in attrs, 'unexpected HCB node member')
                    attrs[child[0]] = child[1]
            require(self.pos == end, 'HCB node boundary differs')
            return 'node', (name, attrs, children)
        if code == 2:
            name = self.text()
            kind, value = self.item(depth+1)
            require(kind == 'value', 'HCB term is not a scalar or array')
            return 'term', (name, value)
        if 0x10 <= code <= 0x13:
            return 'value', self.integer(1 << (code-0x10))
        if code == 0x14:
            return 'value', self.text()
        if code == 3:
            return 'value', {'reference': self.integer(4)}
        if code == 4:
            size = self.integer(2)
            require(size <= 4096, 'oversized HCB array')
            values = [self.item(depth+1) for _ in range(size)]
            require(all(kind == 'value' for kind, _ in values), 'invalid HCB array value')
            return 'value', [value for _, value in values]
        raise ValueError('unsupported HCB opcode')


def verify_hosts(hcb):
    reader = HcbReader(hcb)
    kind, root = reader.item()
    require(kind == 'node' and root[0] == 'root' and reader.pos == len(hcb), 'expected a single HCB root')
    stack, managers = [root], []
    while stack:
        _, attrs, children = stack.pop()
        if attrs.get('match_attr') == 'hdf_manager':
            managers.append(children)
        stack.extend(children)
    require(len(managers) == 1, 'expected one HCB hdf_manager')
    names = []
    for _, attrs, _ in managers[0]:
        name, priority = attrs.get('hostName'), attrs.get('priority')
        require(isinstance(name, str) and name and type(priority) is int and 0 <= priority <= 200,
                'HCB host name or priority differs')
        names.append(name)
    require(len(names) == len(set(names)), 'duplicate HCB host name')
    for name, index in HOST_IDS.items():
        require(index < len(names) and names[index] == name, f'HCB host order does not match {name}')


def repair_init(base, hosts_cfg, hal_cfg):
    require(all(isinstance(data, dict) for data in (base, hosts_cfg, hal_cfg)), 'expected init config objects')
    services, jobs = key_index(base.get('services')), key_index(base.get('jobs'))
    old = key_index(hal_cfg.get('services'))
    hosts = key_index(hosts_cfg.get('services'))
    require(len(services) == 33 and len(jobs) == 33, 'base is not the selected 33-service, 33-job layout')
    require(list(old) == ['wifi_hal_service'] and services.get('wifi_hal_service') == old['wifi_hal_service'],
            'base wifi_hal_service differs from the supplied legacy definition')
    for name, index in HOST_IDS.items():
        require(name not in services and hosts.get(name, {}).get('path') ==
                ['/vendor/bin/hdf_devhost', '-i', str(index), '-n', name],
                f'{name} does not match the cas host contract')
    wifi, wpa = hosts['wifi_host'], hosts['wpa_host']
    require(wifi.get('uid') == 'wifi_host' and wifi.get('gid') == ['wifi_host', 'wifi_group'] and
            wifi.get('ondemand', False) is False and wpa.get('uid') == 'wifi' and
            wpa.get('gid') == ['wifi', 'wifi_group', 'wifi_host'] and wpa.get('ondemand') is True,
            'supplied WLAN host identity or launch mode differs')
    require(wpa.get('permission') == ['ohos.permission.ACCESS_CERT_MANAGER', 'ohos.permission.ACCESS_SYSTEM_APP_CERT'],
            'supplied WPA permissions differ from the selected donor contract')
    require(services.get('wifi_manager_service', {}).get('ondemand') is True, 'Wi-Fi manager is not native on-demand')
    old_jobs = key_index(hal_cfg.get('jobs'))
    prep = old_jobs.get('early-boot', {}).get('cmds')
    early = jobs.get('early-boot', {}).get('cmds')
    post = jobs.get('post-fs', {}).get('cmds')
    start = ['start wifi_hal_service']
    require(isinstance(prep, list) and len(prep) == 5 and all(isinstance(cmd, str) for cmd in prep) and
            isinstance(early, list) and early[-5:] == prep and isinstance(post, list) and post[-1:] == start and
            old_jobs.get('post-fs', {}).get('cmds') == start, 'legacy Wi-Fi preparation entries differ')
    result = copy.deepcopy(base)
    position = next(i for i, item in enumerate(result['services']) if item['name'] == 'wifi_hal_service')
    result['services'][position:position+1] = [copy.deepcopy(hosts[name]) for name in HOST_IDS]
    target_jobs = key_index(result['jobs'])
    target_jobs['early-boot']['cmds'] = early[:-5]
    target_jobs['post-fs']['cmds'] = post[:-1]+prep
    return result


def build_wifi_hosts(args, out):
    lock = json.loads(read_file(args.wifi_lock, 65536))
    pins = lock.get('sha256') if isinstance(lock, dict) else None
    require(isinstance(pins, dict) and set(pins) == PINS and all(
        isinstance(value, str) and re.fullmatch(r'[0-9a-f]{64}', value) for value in pins.values()
    ), 'fill every digest in profiles/cas-wifi-hosts.example.json')
    require(args.wifi_system_root is not None and (args.wifi_system_root/'bin').is_dir() and
            args.wifi_vendor_root is not None and (args.wifi_vendor_root/'bin').is_dir(),
            'supply locally extracted system and vendor roots')
    obsolete = args.wifi_system_root/'bin/wifi_hal_service'
    require(not obsolete.exists() and not obsolete.is_symlink(), 'legacy Wi-Fi HAL executable exists; this recipe does not match')
    devhost = pinned(args.wifi_vendor_root/'bin/hdf_devhost', 'hdf_devhost', pins, 16 * 1024 * 1024)
    require(len(devhost) >= 64 and devhost[:6] == b'\x7fELF\x02\x01' and
            struct.unpack_from('<H', devhost, 18)[0] == 183, 'expected a pinned AArch64 hdf_devhost')
    base = json.loads(pinned(args.base_init, 'base_init', pins, 4 * 1024 * 1024))
    hosts = json.loads(pinned(args.wifi_hosts_cfg, 'hdf_devhost_cfg', pins, 1024 * 1024))
    hal = json.loads(pinned(args.wifi_legacy_hal, 'wifi_hal_cfg', pins, 1024 * 1024))
    verify_hosts(pinned(args.wifi_hcb, 'hdf_default_hcb', pins, 1024 * 1024))
    result = repair_init(base, hosts, hal)
    out.mkdir()
    cfg = out/'hmos/overrides/init.cfg'
    cfg.parent.mkdir(parents=True)
    with cfg.open('x', encoding='utf-8') as stream:
        json.dump(result, stream, ensure_ascii=False, indent=2)
        stream.write('\n')
    return [cfg], {'hosts': HOST_IDS, 'hcb_changed': False, 'device_verified': False}
