import sys, time
try:
    import serial
except Exception:
    sys.stderr.write('pyserial import failed\n'); sys.exit(1)
PORT='COM38'; DURATION=60
KEYS=('noteapi','todo fetch','todo update','entries loaded','fetch complete',
      'sync','credentials','status','wifi','ip_','got ip','dhcp')
s=serial.Serial(PORT,115200,timeout=0.2)
try: s.setDTR(False); s.setRTS(False)
except Exception: pass
print('SYNC PROBE %ds' % DURATION, flush=True)
t0=time.time(); buf=b''; total=0
while time.time()-t0<DURATION:
    d=s.read(4096)
    if not d: continue
    total+=len(d); buf+=d
    while b'\n' in buf:
        line,buf=buf.split(b'\n',1)
        txt=line.decode('utf-8','replace').rstrip('\r')
        low=txt.lower()
        if any(k in low for k in KEYS):
            print(txt, flush=True)
print('DONE bytes=%d' % total, flush=True)
s.close()
