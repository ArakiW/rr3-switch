"""Read one Eden archive, never the live card. No third-party dependencies."""
import argparse
import re
from pathlib import Path

# One complete snapshot from ONE frame. Never combine fields across records.
ROW = re.compile(rb'phase=audio-pipeline ordinal=(\d+) target=[0-9a-fA-F]+ frame=(\d+) pulls=(\d+) wav=(\d+) mp3=(\d+) mix=(\d+) mixnz=(\d+) pcm=(\d+) nonzero=(\d+) submitted=(\d+) released=(\d+) drops=(\d+) error=(\d+) ms=(\d+) released_frames=(\d+) end(?:\s|$)')
KEYS = ('frame', 'pulls', 'wav', 'mp3', 'mix', 'mixnz', 'pcm', 'nonzero', 'submitted', 'released', 'drops', 'error', 'ms', 'released_frames')


REFUSALS = re.compile(rb'phase=audio-refusals ordinal=(\d+) target=[0-9a-fA-F]+ frame=(\d+) budget=(\d+) slot=(\d+) lock=(\d+) inactive=(\d+) invalid=(\d+) external=(\d+) cancelled_frames=(\d+) end(?:\s|$)')
REASONS = ('budget','slot','lock','inactive','invalid','external','cancelled_frames')


def last_records(lines):
    reasons = {}
    key = None
    row = None
    for line in lines:
        why = REFUSALS.search(line)
        if why:
            values = tuple(map(int, why.groups()))
            reasons[values[:2]] = dict(zip(REASONS, values[2:]))
        match = ROW.search(line)
        if match:
            ordinal, *counts = map(int, match.groups())
            item = dict(zip(KEYS, counts))
            if row is None or item['frame'] >= row['frame']:
                row = item
                key = ordinal, row['frame']
    return row, reasons.get(key)


def last_snapshot(lines):
    return last_records(lines)[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    args = parser.parse_args()
    log = args.archive / 'rr3-native-rehost.guest-view.log'
    if not log.is_file():
        parser.exit(2, 'NOT MEASURED: missing archived guest log\n')
    with log.open('rb') as stream:
        row, reasons = last_records(stream)
    if row is None:
        parser.exit(2, 'NOT MEASURED: no complete audio-pipeline snapshot\n')
    print(' '.join(f'{key}={n}' for key, n in row.items()))
    print('Queue refusals:', ' '.join(f'{k}={v}' for k,v in reasons.items()) if reasons is not None else 'NOT MEASURED at this snapshot')
    print('Hardware audibility: NOT MEASURED (Eden archive)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
