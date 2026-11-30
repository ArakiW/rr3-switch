"""Exercise the same width policy and line breaker as GlyphVector, without the guest."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def test_glyph_reward_wrap():
    compiler = os.getenv("RR3_HOST_CXX") or shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        raise RuntimeError("Set RR3_HOST_CXX to a host C++ compiler")
    build = ROOT.parent / ".build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build, prefix="reward-wrap-") as work:
        exe = Path(work) / ("wrap.exe" if os.name == "nt" else "wrap")
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Iinclude",
                        "tests/host/glyph_reward_wrap_selftest.cpp", "-o", exe], cwd=ROOT, check=True)
        subprocess.run([exe], check=True, timeout=10)


if __name__ == "__main__":
    test_glyph_reward_wrap()
