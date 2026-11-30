"""Exercise the present blit (not guest drawing) with a one-pixel guest clip.

Compile the actual small presentation block against a four-pixel GL double.
No driver, game assets, Switch build or emulator is needed.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'native-switch/source/guest_view_probe.cpp'


def test_present_scissor():
    text = SOURCE.read_text(encoding='utf-8')
    start = text.index('glBindFramebuffer(kReadFramebuffer, presentFbo);')
    end = text.index('guestViewSetHostBinding(false);', start)
    present = text[start:end]
    source = r'''
#include <algorithm>
#include <cassert>
enum { GL_SCISSOR_TEST, GL_COLOR_CLEAR_VALUE, GL_COLOR_BUFFER_BIT, GL_LINEAR,
       GL_FRAMEBUFFER, kReadFramebuffer, kDrawFramebuffer };
bool clip;
int back[4];
float clearColor[4];
const int presentFbo=1, viewWidth=4, viewHeight=1;
void glBindFramebuffer(int,int) {}
void glGetFloatv(int,float*) {}
void glClearColor(float,float,float,float) {}
void glDisable(int cap) {assert(cap==GL_SCISSOR_TEST); clip=false;}
void glEnable(int cap) {assert(cap==GL_SCISSOR_TEST); clip=true;}
void put(int x,int v) { if (!clip || x==1) back[x]=v; }
void glClear(int) {for (int x=0;x<4;++x) put(x,0);}
void blit(int,int,int,int,int l,int,int r,int,int,int) {
    for (int x=l;x<r;++x) put(x,2);
}
void check(bool fullScreen, bool scissorTest) {
    struct { int x,y,width,height; } target{fullScreen?0:1,0,fullScreen?4:2,1};
    clip=scissorTest;
    std::fill_n(back,4,1);  // the previous frame
''' + present + r'''
    assert(clip==scissorTest);
    for(int i=0;i<4;++i)
        assert(back[i]==((i>=target.x && i<target.x+target.width)?2:0));
}
int main() {check(true,true);check(true,false);check(false,true);check(false,false);}
'''
    compiler = os.environ.get('CXX') or shutil.which('g++') or 'c++'
    build = ROOT / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        exe = Path(tmp) / ('present.exe' if os.name == 'nt' else 'present')
        subprocess.run([compiler, '-x', 'c++', '-std=c++11', '-', '-o', str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    test_present_scissor()
    print('PASS: fullscreen/letterbox replace stale pixels and restore guest scissor (4 cases)')
