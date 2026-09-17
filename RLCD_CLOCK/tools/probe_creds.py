import sys, time, serial
s = serial.Serial('COM38', 115200, timeout=0.2)
try: s.setDTR(False); s.setRTS(False)
except Exception: pass
print('PROBE 40s - 观察凭据与同步', flush=True)
KEYS = ('noteapi','token_len','todo fetch','entries loaded','fetch complete',
        'credentials','sync','wifi','sta','connect','ip_', 'got ip')
t0=time.time(); buf=b''; total=0
while time.time()-t0 < 40:
    d = s.read(4096)
    if not d: continue
    total += len(d); buf += d
    while b'\n' in buf:
        line, buf = buf.split(b'\n', 1)
        t = line.decode('utf-8','replace').rstrip('\r')
        if any(k in t.lower() for k in KEYS):
            print(t, flush=True)
print('DONE bytes=%d' % total, flush=True)
s.close()
