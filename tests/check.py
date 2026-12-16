"""Integration and failure tests. Every write is inside a new temporary directory."""
from collections import Counter
import hashlib
from pathlib import Path
import random
import resource
import signal
import re
import shutil
import subprocess
import sys
import tempfile

def locate(tool):
    path = shutil.which(tool)
    if not path:
        raise SystemExit(f"Cannot find {tool}. Supply GENSORT and VALSORT to make check.")
    return str(Path(path).resolve())

sorter, gen, val = map(locate, sys.argv[1:4])
def run(*args, fail=False, cwd=None):
    p = subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=90)
    if (p.returncode != 0) != fail or p.returncode < 0:
        raise RuntimeError(f"exit {p.returncode} {args}\n{p.stdout}\n{p.stderr}")
    return p.stdout + p.stderr

def verify(condition, msg):
    if not condition:
        raise RuntimeError(msg)

def exact(src, out, width, key):
    data = out.read_bytes()
    before = Counter(src[i:i+width] for i in range(0,len(src),width))
    after = [data[i:i+width] for i in range(0,len(data),width)]
    verify(Counter(after) == before, "full records changed")
    verify(all(a[:key] <= b[:key] for a,b in zip(after,after[1:])), "wrong order")

def main(d):
    print("madsort sha256", hashlib.sha256(Path(sorter).read_bytes()).hexdigest())
    verify(run(sorter, '--version').strip() == 'MadSort (JouleSort 2026)', 'version')
    verify('Usage: madsort ' in run(sorter, '--help'), 'usage')
    verify(run(sorter, '--unknown', fail=True).startswith('madsort:'), 'error prefix')
    src, out = d/'input', d/'output'
    a, b = d/'scratch-a', d/'scratch-b'
    a.mkdir()
    b.mkdir()
    jobs = 0
    for count, flags in [(1, ['-a']), (100003, []), (125003, ['-s']),
                         (200017, ['-a']), (200017, ['-a','-s'])]:
        checksum = int(run(gen,*flags,'-c','-t2','-b31',str(count),src.name,cwd=d).strip(),16)
        raw = src.read_bytes()
        verify(len(raw)==100*count, "generator length")
        variants = [('plain', [src,out]), ('direct', ['--direct','--stats','-j','3','-m','96M',
                    '-T',a,'-T',b,'--keep','3M','-o',out,src])]
        if '-a' in flags:
            variants.extend([('indy', ['--indy',src,out]),
                             ('indy-direct', ['--indy','--direct','--ranges','37','-j','2','-m','32M',src,out])])
        if count==200017:
            variants.append(('fixed-field', ['-processes=2','-memory=32M','-format=size:100',
                '-field=name:key,size:10,off:0,character','-key=key','-statistics',
                f'-in_file={src}',f'-out_file={out}',f'-temp={a}']))
        for name, args in variants:
            status = run(sorter,*args)
            if name=='plain': verify(not status,"unexpected output from quiet sort")
            if name=='direct': verify('direct=1' in status,"missing direct I/O stats")
            report = run(val,'-t2',out.name,cwd=d)
            def field(label):
                return re.search(rf'(?m)^{label}:\s+(\S+)',report)[1]
            verify('SUCCESS' in report and int(field('Records')) == count and
                   int(field('Checksum'),16)==checksum and out.stat().st_size==100*count,report)
            verify(raw==src.read_bytes(),'input changed')
            exact(raw,out,100,10)
            print('PASS',name,' '.join(flags) or 'binary',count,hex(checksum),flush=True)
            jobs += 1
            out.unlink()
        src.unlink()
    # Some valsort 1.5 builds hang on an empty file. Verify that boundary directly.
    src.write_bytes(b'')
    run(sorter,src,out)
    verify(out.read_bytes()==b'', 'empty input')
    out.unlink()
    rng=random.Random(20261215)
    for w,k,n in [(19,1,7001),(64,8,30109),(48,17,4099),(128,16,100001),(1,1,10007)]:
        raw=b''.join((b'X'*min(k,8) if w==128 else rng.randbytes(min(k,8)))+
                     rng.randbytes(w-min(k,8)) for _ in range(n))
        src.write_bytes(raw)
        run(sorter,'--record-size',str(w),'--key-size',str(k),'-j','2','-m','32M',src,out)
        exact(raw,out,w,k)
        out.unlink()
    raw=b''.join(b'Z'*10+rng.randbytes(90) for _ in range(131077))
    src.write_bytes(raw)
    for mode in ('--indy','--daytona'):
        stats=run(sorter,mode,'--stats','--direct','--ranges','1','-j','1','-m','8M',src,out)
        verify('overflow=1' in stats,stats)
        exact(raw,out,100,10)
        out.unlink()
    print('PASS empty, alternate widths, equal keys and forced multi-run merges')
    # Force a failure in the output write after routing everything to RAM.
    def cap_writes():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE,(4096,4096))
    limited=subprocess.run([sorter,'--keep','32M','-m','96M','-j','1',src,out],
                           preexec_fn=cap_writes,capture_output=True,timeout=30)
    verify(limited.returncode==1 and b'pwrite' in limited.stderr and not out.exists()
           and src.read_bytes()==raw,'failed write published a file or modified input')
    # Two independent processes must never replace each other's result.
    contenders=[subprocess.Popen([sorter,src,out],stderr=subprocess.PIPE) for _ in range(2)]
    for contender in contenders: contender.communicate(timeout=30)
    verify(sorted(c.returncode for c in contenders)==[0,1], 'output race')
    exact(raw,out,100,10)
    out.unlink()
    print('PASS injected write failure and competing output publishers')
    src,out=d/'input file',d/'output file'
    src.write_bytes(b'Y'*100)
    run(sorter,src,out)
    verify(out.read_bytes()==src.read_bytes(), 'spaces in filenames')
    out.unlink()
    src.write_bytes(b'broken')
    run(sorter,src,out,fail=True)
    verify(not out.exists(),'partial record published')
    src.write_bytes(b'\x00'*100)
    run(sorter,'--indy',src,out,fail=True)
    verify(not out.exists(),'rejected input published')
    src.write_bytes(b'X'*100)
    for flags in (['--unknown'],['-j','0'],['--key-size','101'],['--indy','--daytona'],
                  ['--keep','1G','-m','512M'],['-T',d/'missing'],['-method=radix']):
        run(sorter,*flags,src,out,fail=True)
        verify(not out.exists(),'failed command published')
    run(sorter,src,src,fail=True)
    out.symlink_to(src)
    run(sorter,src,out,fail=True)
    verify(out.is_symlink() and src.read_bytes()==b'X'*100,'symlink damage')
    out.unlink()
    out.write_bytes(b'keep')
    run(sorter,src,out,fail=True)
    verify(out.read_bytes()==b'keep','overwritten output')
    verify(not list(a.iterdir()) and not list(b.iterdir()),'scratch files leaked')
    print('PASS invalid input, bad options, failed scratch, same path, symlink and existing output')
    print(f'PASS {jobs} gensort/valsort checks with full-record comparison')

if __name__=='__main__':
    with tempfile.TemporaryDirectory(prefix='madsort-check-',dir='.') as tmp:
        main(Path(tmp))
