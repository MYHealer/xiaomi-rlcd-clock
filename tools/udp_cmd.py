"""WiFi UDP 调试通道客户端（端口 3333）。

为什么用 UDP 而不是串口：ESP32-S3 原生 USB Serial/JTAG 在主机侧【写】时
不可靠（设备一忙就 Write timeout），但【读】稳定。控制走 UDP，日志也从
UDP 回传，串口仅作备份。

协议（见 main/network/xiaomi_note_selftest.cpp udp_task）：
  1) 先发一个空包完成握手 —— 设备记住对端地址后才会回传日志。
  2) 之后每次发一行命令，设备在独立任务里执行。

用法:
    python tools/udp_cmd.py "s"                     # 单条命令，收 6 秒
    python tools/udp_cmd.py "m 1" --wait 10         # 收 10 秒
    python tools/udp_cmd.py "m 1" "m 1" "m 2"       # 连发多条，每条间隔等收
    python tools/udp_cmd.py --listen 15             # 只监听

设备 IP 从 --host 指定，默认 192.168.1.100（可用 --scan 自动发现）。
"""
import argparse
import socket
import sys
import time

PORT = 3333


def listen(sock, seconds, out):
    """收 seconds 秒，逐行打印并写入 out。"""
    sock.settimeout(0.5)
    t0 = time.time()
    while time.time() - t0 < seconds:
        try:
            data, _ = sock.recvfrom(4096)
        except socket.timeout:
            continue
        text = data.decode("utf-8", errors="replace")
        for line in text.splitlines():
            if not line.strip():
                continue
            sys.stdout.write(line + "\n")
            sys.stdout.flush()
            out.write(line + "\n")
    out.flush()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmds", nargs="*", help="要发送的命令（可多条）")
    ap.add_argument("--host", default="192.168.1.100", help="设备 IP")
    ap.add_argument("--port", type=int, default=PORT)
    ap.add_argument("--wait", type=float, default=6.0, help="每条命令后收秒数")
    ap.add_argument("--listen", type=float, default=None, help="只监听指定秒数")
    ap.add_argument("--log", default="udp_selftest.log")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # 绑定任意端口，让设备能回传到我们
    sock.bind(("", 0))
    dest = (args.host, args.port)

    with open(args.log, "a", encoding="utf-8") as out:
        # 握手：空包
        sock.sendto(b"", dest)
        time.sleep(0.4)
        listen(sock, 0.5, out)   # 收握手确认

        if args.listen is not None:
            listen(sock, args.listen, out)
            return 0

        for cmd in args.cmds:
            sys.stdout.write("=== SENT: %r ===\n" % cmd)
            out.write("=== SENT: %r ===\n" % cmd)
            sock.sendto(cmd.encode(), dest)
            listen(sock, args.wait, out)

    sock.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
