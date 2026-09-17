import os
import sys
import time
import traceback

try:
    import serial
except Exception:
    sys.stderr.write('pyserial import failed: %s\n' % traceback.format_exc())
    sys.exit(1)

PORT = 'COM38'
DURATION = 240
LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'selftest.log')
LOG = os.path.abspath(LOG)

out = None
s = None
try:
    s = serial.Serial(PORT, 115200, timeout=1)
    try:
        s.setDTR(False)
        s.setRTS(False)
    except Exception:
        pass

    out = open(LOG, 'wb')
    # 正常进度走 stdout：PowerShell 会把子进程的 stderr 当作错误记录
    # （NativeCommandError），导致脚本明明成功、外层却拿到 exit code 1。
    # ★ 只有【真错误】才写 stderr（见下方 CAPTURE FAILED），
    #   否则一旦全部改走 stdout，抓取真失败时就无法被调用方察觉。
    sys.stdout.write('OPENED %s -> %s\n' % (PORT, LOG))
    sys.stdout.flush()

    t0 = time.time()
    total = 0
    while time.time() - t0 < DURATION:
        data = s.read(4096)
        if data:
            out.write(data)
            out.flush()
            total += len(data)

    # 成功终止标记也走 stdout —— 与 OPENED 同理，让外层拿到干净的退出码。
    sys.stdout.write('DONE bytes=%d\n' % total)
    sys.stdout.flush()
except Exception:
    sys.stderr.write('CAPTURE FAILED: %s\n' % traceback.format_exc())
    sys.stderr.flush()
finally:
    if out:
        out.close()
    if s:
        try:
            s.close()
        except Exception:
            pass
