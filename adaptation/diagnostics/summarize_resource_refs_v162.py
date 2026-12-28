#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Summarize resource builds, owner release and final zero references."""

import argparse
from collections import Counter
import json
from pathlib import Path

STAGES = {'build_result', 'resource_owner_release', 'delete_pre', 'delete_post'}


def summarize(stream):
    counts = Counter()
    lifetimes = {}
    invalid = unpaired = duplicate_builds = 0
    for line in stream:
        if not line.strip():
            continue
        try:
            event = json.loads(line)
        except json.JSONDecodeError:
            invalid += 1
            continue
        if not isinstance(event, dict) or not isinstance(event.get('stage'), str):
            invalid += 1
            continue
        stage = event['stage']
        if stage not in STAGES:
            continue
        counts[stage] += 1
        resource, generation = event.get('resource'), event.get('generation')
        if not isinstance(resource, str) or not resource or type(generation) is not int or generation < 0:
            unpaired += 1
            continue
        key = (resource, generation)
        if stage == 'build_result':
            if event.get('ok') is True:
                if key in lifetimes:
                    duplicate_builds += 1
                else:
                    lifetimes[key] = {'released': False, 'final_zero': False}
        elif key not in lifetimes:
            unpaired += 1
        elif stage == 'resource_owner_release':
            lifetimes[key]['released'] = True
        elif stage == 'delete_post' and type(event.get('refs')) is int and event['refs'] == 0:
            lifetimes[key]['final_zero'] = True
    return {
        'stage_counts': dict(counts), 'successful_generations': len(lifetimes),
        'without_owner_release': sum(not item['released'] for item in lifetimes.values()),
        'without_final_zero': sum(not item['final_zero'] for item in lifetimes.values()),
        'duplicate_builds': duplicate_builds, 'unpaired_events': unpaired, 'invalid_lines': invalid,
        'note': 'Resource keys are paired only within an explicit generation and are not emitted.',
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    with args.trace.open(encoding='utf-8') as stream:
        report = summarize(stream)
    with args.output.open('x', encoding='utf-8') as stream:
        json.dump(report, stream, indent=2, sort_keys=True)
        stream.write('\n')
    print(json.dumps(report, sort_keys=True))


if __name__ == '__main__':
    main()
