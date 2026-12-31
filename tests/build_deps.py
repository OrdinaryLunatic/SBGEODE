"""Verify incremental DJGPP builds without touching the checkout's output."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import os
import sys


def exercise(src):
    root = Path(tempfile.mkdtemp(prefix='sbgeode-deps-'))
    print('Build directory', root)
    shutil.copytree(src, root/'src', ignore=shutil.ignore_patterns('output'))
    os.chdir(root/'src')
    os.environ.pop('COM1_FIFO16', None)
    os.environ.pop('VERSION', None)
    os.environ.pop('MAKEFLAGS', None)
    exe = Path('output/sbemu.exe')
    main = Path('output/main.o')

    def make(*args):
        p = subprocess.run(['make', '-j4', *args], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        if p.returncode:
            print(p.stdout[-1800:])
            p.check_returncode()

    def mtimes():
        return {p: p.stat().st_mtime_ns for p in Path('output').rglob('*.o')}

    make()
    baseline = exe.read_bytes()
    print('clean', hashlib.sha256(baseline).hexdigest())
    times = mtimes()
    stamp = exe.stat().st_mtime_ns
    cards = {p.name for p in times if p.name.startswith('sc_')}
    assert cards == {'sc_geode.o'} and not any('drivers' in p.parts for p in times)
    assert len(times) == 30 and len(list(Path('output').rglob('*.d'))) == len(times)-1
    make('V=1')
    assert mtimes() == times and exe.stat().st_mtime_ns == stamp
    print('PASS no-op and V')
    for header, targets in [('sbemu/sbemu.h', [main, Path('output/sbemu/sbemu.o')]),
                            ('sbemu/dbopl.h', [Path('output/sbemu/dbopl.o')]),
                            ('sbemu/tsf.h', [Path('output/vmpu.o')])]:
        Path(header).touch()
        make(*map(str, targets))
        new = mtimes()
        assert all(new[t] > times[t] for t in targets), header
        assert new[Path('output/irqguard.o')] == times[Path('output/irqguard.o')]
        times = new
        print('PASS', header, targets)
    for opt in ('COM1_FIFO16=1', 'VERSION=probe', 'DEBUG=1', 'CC='+shutil.which('i586-pc-msdosdjgpp-gcc'),
                'CFLAGS=-O1 -D__DOS__ -DSBEMU -I./mpxplay -I./sbemu -DDEBUG=0 -DMAIN_SBEMU_VER=\\"probe\\"'):
        for args in ([opt], []):
            old = main.stat().st_mtime_ns
            make(str(main), *args)
            assert main.stat().st_mtime_ns > old
        print('PASS option and restore', opt)
    Path('makefile').touch()
    make()
    assert all(value > times[p] for p, value in mtimes().items())
    assert exe.read_bytes() == baseline
    print('PASS makefile, binary equal')
    times = mtimes()
    make('LDFLAGS=-lstdc++ -lm -Wno-attributes')
    assert times == mtimes() and exe.read_bytes() != baseline
    make()
    assert times == mtimes() and exe.read_bytes() == baseline
    print('PASS unstripped link and return, objects untouched')
    make('distclean')
    assert not exe.exists() and not mtimes() and not list(Path('output').rglob('*.d'))
    print('PASS distclean')


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('Assertions required')
    exercise(Path(sys.argv[1]).resolve() if len(sys.argv) > 1
             else Path(__file__).resolve().parents[1]/'src')
