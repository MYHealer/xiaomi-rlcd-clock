# 只读串口 45 秒，抓待办页按键相关日志（不写 selftest.log，避免覆盖自测结果）
import sys, time, traceback
try:
    import serial
except Exception:
    sys.stderr.write('pyserial import failed\n'); sys.exit(1)

PORT = 'COM38'
DURATION = 45
KEYS = ('todo', 'ok_page', 'home key', 'not writable', 'toggle',
        'confirm', 'selection', 'settings_page', 'active_work_page',
        'xfer', 'AIRKAN', 'key_code', 'key action')

s = serial.Serial(PORT, 115200, timeout=0.2)
try:
    s.setDTR(False); s.setRTS(False)
except Exception:
    pass

print('PROBE START %ds - 现在请在待办页按 OK/回车' % DURATION, flush=True)
t0 = time.time(); total = 0; hits = 0
buf = b''
while time.time() - t0 < DURATION:
    data = s.read(4096)
    if not data:
        continue
    total += len(data)
    buf += data
    while b'\n' in buf:
        line, buf = buf.split(b'\n', 1)
        txt = line.decode('utf-8', 'replace').rstrip('\r')
        low = txt.lower()
        if any(k.lower() in low for k in KEYS):
            print(txt, flush=True)
            hits += 1
print('PROBE DONE bytes=%d relevant=%d' % (total, hits), flush=True)
s.close()
