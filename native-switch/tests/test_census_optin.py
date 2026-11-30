"""Run the production configuration reader: diagnostic attachment is opt-in."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    build = root.parent / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        tmp = Path(tmp)
        exe = tmp / ('config.exe' if os.name == 'nt' else 'config')
        code = '#include "rr3/diagnostic_census.hpp"\nint main(int argc,char** argv){return rr3::diagnosticCensusRequested(argv[1],argv[2])?1:0;}'
        subprocess.run([os.getenv('RR3_HOST_CXX') or 'g++','-std=c++17','-Iinclude','-x','c++','-','-o',str(exe)],input=code,text=True,cwd=root,check=True)
        conf = tmp / 'config'
        for env, text, want in [('',None,0),('1',None,1),('', 'fmod=real',0),('', ' census=on # test',1),('0','census=1',0),('1','census=on\ncensus=off',0),('','census=onion',0)]:
            if text is not None: conf.write_text(text)
            assert subprocess.run([exe,env,conf]).returncode == want
        print('PASS: absent, explicit opt-in, explicit off, malformed and conflicting settings')
