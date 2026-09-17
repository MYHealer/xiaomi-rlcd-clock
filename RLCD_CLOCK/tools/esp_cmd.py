"""双向串口工具：发命令 + 收日志，一个进程独占 COM38。

用法:
    python tools/esp_cmd.py t                  # 发 't' 收 4 秒
    python tools/esp_cmd.py "w 1" --wait 30    # 发 'w 1'，收 30 秒
    python tools/esp_cmd.py --listen 20        # 只监听 20 秒

日志同时写 selftest.log（追加），便于事后 grep。
"""
import argparse
import os
import sys
import time

try:
    import serial
except Exception:
    sys.stderr.write("pyserial import failed\n")
    sys.exit(1)

PORT = "COM38"
BAUD = 115200
LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "selftest.log")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", nargs="?", default=None, help="要发送的命令")
    ap.add_argument("--wait", type=float, default=4.0, help="发送后接收秒数")
    ap.add_argument("--listen", type=float, default=None, help="只监听指定秒数")
    args = ap.parse_args()

    s = serial.Serial(PORT, BAUD, timeout=0.2)
    try:
        s.setDTR(False)
        s.setRTS(False)
    except Exception:
        pass

    # 丢掉上电噪声
    s.reset_input_buffer()

    if args.cmd:
        payload = (args.cmd + "\r\n").encode()
        s.write(payload)
        s.flush()
        sys.stdout.write("SENT: %r\n" % args.cmd)

    duration = args.listen if args.listen is not None else args.wait
    log_path = os.path.abspath(LOG)
    t0 = time.time()
    total = 0
    with open(log_path, "ab") as out:
        while time.time() - t0 < duration:
            data = s.read(4096)
            if data:
                out.write(data)
                out.flush()
                total += len(data)
    s.close()
    sys.stdout.write("DONE bytes=%d -> %s\n" % (total, log_path))


if __name__ == "__main__":
    main()
