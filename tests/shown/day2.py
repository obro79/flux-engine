"""The day has ended. Everything is started again in the same folders, with a setup that has no end-of-day. Can anybody trade?"""
import sys,time
sys.path.insert(0, str(__import__('pathlib').Path(__file__).parents[1]))
import nasdaq_trade as t
x=t.Exchange(False,1,linger=300)
def tryin(what):
    s=x.session('ALPHA',direct=True)
    for _ in range(60):
        try: s.login(); print(what,': logged in, session',s.session,flush=True); break
        except (ConnectionError,PermissionError) as e: err=e; time.sleep(.05)
    else: print(what,': no login:',err); return
    s.poll(.5); print('   heard',[(n,f.get('event_code')) for _,n,f in s.messages], 'over' if s.ended else '')
    return s
try:
    tryin('morning')
    x.ended=True; x.new_setup(); time.sleep(1.5)
    x.ended=False; x.write_setup()
    x.kill(x.gate,0); x.kill(x.up,0); x.start(0); x.start_gate(0)
    s=tryin('next morning, same folder, everything started again')
    time.sleep(1.5); tryin('a little later')
    print(x.log(900))
finally: x.close()
