"""扫描项目中未走 PSRAM 的大块内存分配点（内存规划用）。

判据：heap_caps_* 分配且 size >= 4KB 且 caps 不含 SPIRAM。
这类分配会挤占内部 RAM（ESP32-S3 上只有约 121KiB 可用），是 OOM 的高危来源。
"""
import os
import re
import sys

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

PATTERNS = [
    re.compile(r"heap_caps_malloc\(\s*([^,]+?)\s*,\s*([^)]*)\)"),
    re.compile(r"heap_caps_aligned_alloc\([^,]+,\s*([^,]+?)\s*,\s*([^)]*)\)"),
    re.compile(r"heap_caps_calloc\(\s*([^,]+),\s*([^,]+),\s*([^)]*)\)"),
]


def parse_size(expr: str) -> int:
    """尽力把 C 表达式换算成字节数；无法确定则返回 -1。"""
    e = expr.strip()
    # 只处理纯数字 / 数字*1024 / N*1024 形式
    m = re.fullmatch(r"(\d+)\s*\*\s*1024", e)
    if m:
        return int(m.group(1)) * 1024
    m = re.fullmatch(r"(\d+)", e)
    if m:
        return int(m.group(1))
    # kXxx 常量：取标识符里数字后缀猜测，如 kAdtsBufSize 无数字则放弃
    return -1


def main() -> int:
    rows = []
    for root, dirs, files in os.walk("."):
        dirs[:] = [d for d in dirs if d not in ("build", ".git", "managed_components")]
        for f in files:
            if not f.endswith((".c", ".cpp", ".h")):
                continue
            path = os.path.join(root, f)
            try:
                txt = open(path, encoding="utf-8", errors="replace").read()
            except OSError:
                continue
            for ln, line in enumerate(txt.splitlines(), 1):
                for pat in PATTERNS:
                    m = pat.search(line)
                    if not m:
                        continue
                    groups = m.groups()
                    caps = groups[-1]
                    size_expr = groups[0]
                    n = parse_size(size_expr)
                    if "SPIRAM" in caps:
                        continue
                    if n < 4096:
                        continue
                    rel = path.lstrip(".\\/").replace("\\", "/")
                    rows.append((n, rel, ln, line.strip()[:110], size_expr))

    rows.sort(key=lambda r: -r[0])
    print("=== 未走 PSRAM 且 >=4KB 的分配点 ===")
    for n, rel, ln, code, expr in rows:
        print(f"{n:>7}B  {rel}:{ln}")
        print(f"          {code}")
    print(f"--- 共 {len(rows)} 处 ---")

    # 额外报告：caps 为 INTERNAL / 空（即默认 malloc 语义）的大块
    print()
    print("=== 其中 caps 明确为 INTERNAL 的 ===")
    for n, rel, ln, code, expr in rows:
        if "INTERNAL" in code:
            print(f"{n:>7}B  {rel}:{ln}  {expr}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
