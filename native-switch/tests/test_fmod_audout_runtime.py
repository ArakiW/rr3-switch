"""Build the real mixer adapter/worker against a deterministic mock audout service."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def test_fmod_audout_runtime():
    compiler = (os.getenv('RR3_HOST_CXX') or shutil.which('g++') or
                shutil.which('x86_64-w64-mingw32-g++') or shutil.which('clang++'))
    if not compiler:
        raise RuntimeError('Set RR3_HOST_CXX to a C++20 host compiler')
    build = ROOT.parent / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build, prefix='audout-test-') as work:
        exe = Path(work) / ('audout-test.exe' if os.name == 'nt' else 'audout-test')
        subprocess.run([compiler, '-std=gnu++20', '-O2', '-pthread', '-Wall', '-Wextra',
                        '-Itests/host/audout_mock', '-Iinclude', 'source/fmod_audio_stub.cpp',
                        'source/fmod_audout.cpp', 'tests/host/audout_mock_test.cpp', '-o', exe],
                       cwd=ROOT, check=True)
        subprocess.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    test_fmod_audout_runtime()
