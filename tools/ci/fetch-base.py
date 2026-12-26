#!/usr/bin/env python3
# Copyright 2026 The Krypton Authors
# Use of this source code is governed by the GPL-3.0 license in LICENSE.
"""Retrieve the signed stable delta base through the shared release checks."""

import argparse
import importlib.util
import json
from pathlib import Path
import time


ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', required=True)
    parser.add_argument('--target-version', required=True)
    parser.add_argument('--release-source', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    script = args.release_source.resolve(strict=True) / 'tools/prepare-release-assets.py'
    spec = importlib.util.spec_from_file_location('release_assets', script)
    release = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(release)
    release.version(args.version)
    release.version(args.target_version)
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=False)
    logs = work / 'logs'
    logs.mkdir()
    packager = release.load_module('package_browser', ROOT / 'tools/package-browser.py')
    info, record, patcher, _, bridge = release.published_base(
        None, work, packager, logs, args.target_version)
    if info['version'] != args.version or bridge is None:
        raise ValueError('The verified public stable base changed after the release was planned')
    plan = {'package': str(record), 'patcher': str(patcher), 'bridge': str(bridge),
            'sequence': max(time.time_ns() // 1_000_000, info['sequence'] + 2)}
    (work / 'verified.json').write_text(json.dumps(plan, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
