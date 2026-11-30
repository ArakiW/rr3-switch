"""Archive evidence must be a complete, same-frame audio record."""
from pathlib import Path
import runpy

read = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/read-audio-round.py'))['last_snapshot']


def test_complete_record():
    prefix = b'phase=audio-pipeline ordinal=1 target=0000000000000000 '
    counters = b'pulls=0 wav=0 mp3=0 mix=0 mixnz=0 pcm=0 nonzero=0 submitted=0 released=0 drops=0 error=0 ms=100 released_frames=0 end\n'
    first = prefix + b'frame=1 ' + counters
    archive = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/read-audio-round.py'))['last_records']
    refusal = b'phase=audio-refusals ordinal=1 target=0 frame=1 budget=4 slot=0 lock=0 inactive=0 invalid=0 external=0 cancelled_frames=0 end\n'
    assert archive([refusal, first])[1]['budget'] == 4
    for bad in (refusal.replace(b'frame=1',b'frame=2'), refusal.replace(b'ordinal=1',b'ordinal=2'),refusal[:-5]):
        assert archive([bad, first])[1] is None
    assert read([first])['pcm'] == 0
    assert read([first.replace(b' end', b'')]) is None
    assert read([b'phase=guest-frame-census frame=200 pcm=0']) is None
    assert read([prefix+b'frame=61 ', counters]) is None
    second = prefix+b'frame=61 '+counters.replace(b'pcm=0', b'pcm=4294967400')
    assert read([second, first, prefix+b'budget exhausted'])['pcm'] == 4294967400


if __name__ == '__main__':
    test_complete_record()
    print('PASS: audio snapshot distinguishes absent, split and measured zero')
