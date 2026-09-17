"""用官方 nvs_partition_gen 生成对照镜像，反推 entry 布局。"""
import sys, subprocess, os, zlib
PY = r"E:/ESP/.espressif/tools/python_env/idf5.5_py3.14_env/Scripts/python.exe"
D  = os.path.abspath("tools/nvsprobe")
csv = os.path.join(D, "probe.csv")
out = os.path.join(D, "probe.bin")
open(csv, "w", encoding="utf-8").write(
    "key,type,encoding,value\n"
    "test_ns,namespace,,\n"
    "tk,data,string,HELLO\n"
    "sk,data,string,AB\n"
)
r = subprocess.run([PY, "-m", "esp_idf_nvs_partition_gen", "generate", csv, out, "0x3000"],
                   capture_output=True, text=True)
if r.returncode != 0:
    print("FAIL", r.stdout[-300:], r.stderr[-500:]); sys.exit(1)
data = open(out, "rb").read()
print(f"probe size={len(data)}")
for i in range(0, min(len(data), 0x200), 32):
    e = data[i:i+32]
    print(f"[0x{i:03X}] " + " ".join(f"{b:02X}" for b in e[:8]) +
          "  k=" + repr(e[8:24].split(b'\x00')[0]) +
          "  crc=0x" + e[24:28][::-1].hex().upper() +
          f"  t=0x{e[28]:02X} span={e[3]}")

# ── 验证 CRC 算法 ─────────────────────────────────
print("\n=== CRC 验证 ===")
def crc_std(b): return zlib.crc32(b) & 0xFFFFFFFF
# 测试: tk entry 在 0x060, span=2 -> 数据区 0x080..0x0A0 (32B)
e_off, span = 0x060, 2
entry = data[e_off:e_off+32]
dat   = data[e_off+32:e_off+32*span]        # 32 字节数据区
stored = int.from_bytes(entry[4:8], 'little')
print(f"tk: stored entry-CRC = 0x{stored:08X}")
for name, src in [
    ("entry[0:4]+data",  bytes(entry[0:4]) + dat),
    ("entry[0:8]+data",  bytes(entry[0:8]) + dat),
    ("entry[0:4]",       bytes(entry[0:4])),
    ("data only",        dat),
]:
    print(f"   {name:20s} -> 0x{crc_std(src):08X}  {'MATCH' if crc_std(src)==stored else ''}")
# data CRC
dcrc_stored = int.from_bytes(entry[24:28], 'little')
print(f"tk: stored data-CRC  = 0x{dcrc_stored:08X}")
val = b"HELLO\x00"
print(f"   crc('HELLO\0')      -> 0x{crc_std(val):08X}  {'MATCH' if crc_std(val)==dcrc_stored else ''}")
