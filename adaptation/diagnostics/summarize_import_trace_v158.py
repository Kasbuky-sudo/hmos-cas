#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
"""Summarize a JSON Lines graphics import trace without emitting identifiers."""

import argparse
from collections import Counter, defaultdict, deque
import json
from pathlib import Path

STAGES = {
    'backend_in', 'backend_valid', 'image_info', 'native_convert',
    'properties', 'create', 'allocate', 'bind', 'device_import', 'device_release',
}


def summarize(stream):
    counts = Counter()
    failures = Counter()
    preceding = Counter()
    chains = defaultdict(lambda: deque(maxlen=16))
    invalid = 0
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
        thread = event.get('thread')
        chain = chains[thread] if isinstance(thread, str) and thread else None
        if chain is not None and stage == 'backend_in':
            chain.clear()
        result = event.get('result')
        if event.get('ok') is False or (type(result) is int and result != 0):
            failures[stage] += 1
            if chain is not None:
                preceding.update(set(chain))
        if chain is not None:
            chain.append(stage)
    return {
        'stage_counts': dict(counts), 'failure_counts': dict(failures),
        'preceding_stage_counts': dict(preceding), 'invalid_lines': invalid,
        'note': 'Same-thread ordering is an association, not evidence of identical resources or causality.',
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
