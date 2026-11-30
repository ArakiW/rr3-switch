"""Run the actual shim's PCM, callback lifetime and low-frame-rate tests."""
from pathlib import Path
import os
import subprocess
import tempfile


def main():
    native = Path(__file__).resolve().parents[1]
    build = native.parent / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build, prefix='fmod-mix-test-') as work:
        exe = Path(work) / ('mix.exe' if os.name == 'nt' else 'mix')
        subprocess.run([os.getenv('RR3_HOST_CXX') or 'g++', '-std=c++20', '-O2', '-pthread',
                        '-Iinclude', 'tests/host/fmod_pcm_selftest.cpp', 'source/mp3_decoder.cpp',
                        '-o', str(exe)], cwd=native, check=True)
        subprocess.run([str(exe)], check=True, timeout=20)


if __name__ == '__main__':
    main()
