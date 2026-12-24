"""在 NVS 备份镜像上原地替换 xiaomi_notes 的三个凭据（等长）。
只改数据字节 + 重算 entry CRC，其它字节一律不动。
用法: nvs_patch.py <in.bin> <out.bin> [--dry]
"""
import struct, sys, zlib

ESZ = 32
T_STRING = 0x21

def crc32(data: bytes) -> int:
    """ESP-IDF 用的标准 CRC32 (IEEE, poly 0xEDB88320)，初值/终值均取反。"""
    return zlib.crc32(data) & 0xFFFFFFFF

def find_entry(data: bytes, ns_idx: int, key: str, page_count: int):
    """在镜像里找 namespace 索引 = ns_idx 且 key 匹配的 string entry，返回 entry 偏移。"""
    kb = key.encode() [:16].ljust(16, b'\x00')
    for off in range(0, len(data), ESZ):
        e = data[off:off+ESZ]
        if len(e) < ESZ or e[0] != 0xFE:      # 只看 Written
            continue
        if e[1] != ns_idx or e[2] != T_STRING:
            continue
        # data entry: key 在 [8..24)，CRC 在 [24..28)，type 在 [28]
        if e[8:24] == kb:
            return off
    return -1

def patch(path_in, path_out, repl: dict, dry=False):
    data = bytearray(open(path_in, 'rb').read())
    print(f"in : {len(data)} bytes")

    # 找 xiaomi_notes 的 namespace index（它的 namespace entry 值是 1）
    ns_idx = None
    for off in range(0, len(data), ESZ):
        e = data[off:off+ESZ]
        if len(e) < ESZ or e[0] != 0xFE:
            continue
        if e[2] == 0x01:  # namespace entry
            name = e[8:24].split(b'\x00')[0].decode('utf-8', 'replace')
            if name == 'xiaomi_notes':
                ns_idx = e[1]
                break
    if ns_idx is None:
        print("!! xiaomi_notes namespace not found"); return False
    print(f"xiaomi_notes namespace index = {ns_idx}")

    for key, newval in repl.items():
        off = find_entry(data, ns_idx, key, 0)
        if off < 0:
            print(f"!! {key}: entry not found"); return False
        e = data[off:off+ESZ]
        span = e[3]
        # 数据区起点 = 本 entry 之后，数据长度上限 = span*32 - 32（首 entry 的最后一字节存 \0）
        data_off = off + ESZ
        old_blob = data[data_off:data_off + span*ESZ - ESZ]
        old_val = old_blob.split(b'\x00')[0]
        nb = newval.encode()
        capacity = span*ESZ - ESZ        # 含结尾 \0 的空间
        if len(nb) + 1 > capacity:
            print(f"!! {key}: new len {len(nb)} > capacity {capacity-1}"); return False
        print(f"   {key}: old_len={len(old_val)} new_len={len(nb)} span={span} cap={capacity} "
              f"{'OK' if len(nb)==len(old_val) else 'LEN-DIFF(ok if fits)'}")

        if dry:
            continue
        # 写数据：新值 + \0，剩余填 0xFF
        payload = nb + b'\x00'
        payload = payload.ljust(capacity, b'\xff')
        data[data_off:data_off + capacity] = payload

        # 重算 entry CRC：覆盖 entry 前 4 字节 + 数据区（不含 key/crc/type 那 8 字节）
        # IDF: crc = crc32(entry[0:4] + data[0:span*32-32])
        crc_src = bytes(data[off:off+4]) + bytes(data[data_off:data_off + capacity])
        new_crc = crc32(crc_src)
        struct.pack_into('<I', data, off+24, new_crc)
        print(f"      -> data@0x{data_off:X} crc=0x{new_crc:08X}")

    if not dry:
        open(path_out, 'wb').write(data)
        print(f"out: {path_out}")
    return True

if __name__ == '__main__':
    import json, argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('inp'); ap.add_argument('out')
    ap.add_argument('--dry', action='store_true')
    a = ap.parse_args()
    creds = json.load(open('E:/ESP/小米互通互联服务/02-工具脚本/.runtime/noteapi_auth.json',
                           encoding='utf-8'))
    patch(a.inp, a.out, {
        'svc_token': creds['token'],
        'ssecurity': creds['ssecurity'],
        'cuid':      creds['cUserId'],
    }, dry=a.dry)
