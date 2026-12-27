"""DESIGN 11: "As the log is the same on both machines, so are the file and the states, byte for byte."""
import sys,time,hashlib,random
sys.path.insert(0, str(__import__('pathlib').Path(__file__).parents[1]))
import nasdaq_trade as t, nasdaq_bytes as b
x=t.Exchange(True,1,options=("--file-mb",1,"--behind-mb",1))
seen=[{}, {}]
def look():
    for i in (0,1):
        d=x.dir/str(i)/"streams"
        if d.exists():
            for f in d.iterdir():
                if 'state' in f.name and 'tmp' not in f.name and 'new' not in f.name and f.name not in seen[i]:
                    try: seen[i][f.name]=f.read_bytes()
                    except OSError: pass
try:
    cs=[b.Client(x,u,1) for u in t.USERS]
    def go(sec):
        end=time.monotonic()+sec
        while time.monotonic()<end:
            for c in cs:
                c.hear()
                if c.s and not c.first and sum(k not in c.done for k in c.order[-60:])<50:
                    for _ in range(4): c.ask()
            look()
    go(6); print(sorted(p.name for p in (x.dir/'0'/'streams').iterdir()))
    i=1-x.led(); x.kill(x.up,i); x.kill(x.gate,i); go(float(sys.argv[1])); x.start(i); x.start_gate(i); x.whole(); go(12)
    for i in (0,1): print(i, sorted(seen[i])); print(sorted(p.name for p in (x.dir/str(i)).iterdir()), sorted(p.name for p in (x.dir/str(i)/'streams').iterdir()))
    both=set(seen[0])&set(seen[1])
    for n in sorted(both):
        p,q=seen[0][n],seen[1][n]; print(n,len(p),len(q),'same' if p==q else f'DIFFERENT, first at byte {next((k for k in range(min(len(p),len(q))) if p[k]!=q[k]),min(len(p),len(q)))}')
    print(x.log(700))
finally: x.close()
