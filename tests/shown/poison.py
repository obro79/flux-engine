"""One record that no gateway writes, sent once to the order port on the loopback, and no gateway ever starts again."""
import sys,time,struct,socket,subprocess
sys.path.insert(0, str(__import__('pathlib').Path(__file__).parents[1]))
import nasdaq_trade as t, venue, os
two='two' in sys.argv
x=t.Exchange(two,1)
try:
    s=x.session('ALPHA'); t.log_in(x,s); x.whole()
    def cmd(act,ident,trader,text,stock=1,price=1000,qty=5,limit=0,side=0):
        body=struct.pack('<H',len(text))+text
        n=(len(body)+45)//46
        w=struct.pack('<BBB?HH',n,limit,0,False,0,0)
        c=struct.pack('<qQQ8sIIHBBHH',0,ident,0,w,price,qty,trader,act,side,stock,0x3245)
        return c+b''.join(body[i*46:(i+1)*46].ljust(46,b'\0')+struct.pack('<H',0x3254) for i in range(n))
    def stamp(n): return struct.pack('<qqQ',time.time_ns(),7,n)
    i=x.led() if two else 0
    p=socket.create_connection(('127.0.0.1',x.native[i]))
    p.sendall(struct.pack('<qQQ8sIIHBBHH',0,int(time.time_ns()),0,b'\0'*8,0,0,0,8,0,0,0x3245))
    time.sleep(.3)
    ouch=bytearray(47); ouch[0:1]=b'O'; ouch[1:5]=struct.pack('>I',1); ouch[5:6]=b'B'; ouch[6:10]=struct.pack('>I',5); ouch[10:18]=b'AAPL    '; ouch[18:26]=struct.pack('>Q',1000); ouch[26:31]=b'0AYNN'
    p.sendall(cmd(11,0,50,stamp(1)+b'short')+cmd(14,1,50,stamp(2)+bytes(ouch)))
    time.sleep(2)
    for k in range(4):
        for j in x.machines:
            r=x.gate[j].poll()
            print('try',k,'gateway',j,'is',('alive' if r is None else f'dead: {r}'), '| exchange', x.up[j].poll())
            if r is not None: x.start_gate(j)
        time.sleep(1.5)
    print(x.log(400))
finally: x.close()
