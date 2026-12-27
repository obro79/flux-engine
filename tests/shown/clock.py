"""A gateway whose clock is an hour ahead says once what time it is, and is gone. What time do the messages have after that?"""
import sys,time,struct,socket
sys.path.insert(0, str(__import__('pathlib').Path(__file__).parents[1]))
import nasdaq_trade as t
x=t.Exchange(False,1)
try:
    s=x.session('ALPHA',direct=True); t.log_in(x,s)
    p=socket.create_connection(('127.0.0.1',x.native[0]))
    def cmd(act,ident,text):
        body=struct.pack('<H',len(text))+text; n=(len(body)+45)//46
        return struct.pack('<qQQ8sIIHBBHH',0,ident,0,bytes([n])+b'\0'*7,0,0,0,act,0,0,0x3245)+b''.join(body[i*46:(i+1)*46].ljust(46,b'\0')+struct.pack('<H',0x3254) for i in range(n))
    # what a gateway writes first on each new connection, on a machine whose clock is an hour ahead
    p.sendall(struct.pack('<qQQ8sIIHBBHH',0,time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW),0,b'\0'*8,0,0,0,8,0,0,0x3245)+cmd(9,0,struct.pack('<qqQ',time.time_ns()+3600*10**9,5,1)))
    time.sleep(.5); p.close()
    for k in range(4):
        s=x.session('ALPHA',direct=True,next_number=1); t.log_in(x,s); s.send('Account Query Request'); time.sleep(1); s.poll(.5)
        print([f['timestamp']/3.6e12 for _,n,f in s.messages][-1], 'h after midnight; the clock says', time.strftime('%H:%M:%S'), 'PT + 3 h')
finally: x.close()
