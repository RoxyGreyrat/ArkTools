# -*- coding: utf-8 -*-
# find_callers.py -- 在 GameAssembly.dll 里找「调用某个函数」的所有 E8 rel32 站点
#
# 用法: python find_callers.py 0x29A7120
# 输出: 每个 call 指令所在的文件偏移、RVA，以及它所属的方法（从 dump.cs 反查）
import io, re, sys
import numpy as np

DLL = r'D:\Games\Hypergryph Launcher\games\Arknights\GameAssembly.dll'
DUMP = r'E:\ark-test\dump.cs'
IMAGE_BASE = 0x180000000

# ---- 节表（写死本版本，前面 objdump -h 已核对过）----
SECTIONS = [
    ('.text', 0x001000, 0x5203C4, 0x000600),
    ('il2cpp', 0x522000, 0x6C94D9C, 0x520A00),
    ('.rdata', 0x71B7000, 0x1755D64, 0x71B5800),
    ('.data', 0x890D000, 0x7DFE00, 0x890B600),
    ('.pdata', 0x93D1000, 0x671FDC, 0x90EB400),
]

def rva_of_off(off):
    for name, va, size, foff in SECTIONS:
        if foff <= off < foff + size:
            return va + (off - foff)
    return None

def off_of_rva(rva):
    for name, va, size, foff in SECTIONS:
        if va <= rva < va + size:
            return foff + (rva - va)
    return None

def load_method_index():
    """返回 [(rva, class, sig)] 按 rva 排序"""
    cls_re = re.compile(r'^\s*(?:abstract |sealed )?class\s+(\w+)\s*:')
    rva_re = re.compile(r'//\s*RVA:\s*0x([0-9A-Fa-f]+)')
    out = []
    cls = ''
    lines = io.open(DUMP, encoding='utf-8', errors='replace').readlines()
    for i, l in enumerate(lines):
        m = cls_re.match(l)
        if m:
            cls = m.group(1)
        m = rva_re.search(l)
        if m:
            r = int(m.group(1), 16)
            if r:
                sig = lines[i + 1].strip() if i + 1 < len(lines) else ''
                out.append((r, cls, sig))
    out.sort()
    return out

def main():
    target_rva = int(sys.argv[1], 16) if len(sys.argv) > 1 else 0x29A7120
    target_va = IMAGE_BASE + target_rva

    data = np.fromfile(DLL, dtype=np.uint8)
    n = data.size
    print('dll bytes', n, 'target VA 0x%X' % target_va)

    idx = np.nonzero(data == 0xE8)[0]
    print('E8 候选', idx.size)

    hits = []
    for o in idx:
        o = int(o)
        if o + 5 > n:
            continue
        rva = rva_of_off(o)
        if rva is None:
            continue
        va = IMAGE_BASE + rva
        disp = int(np.frombuffer(data[o + 1:o + 5].tobytes(), dtype='<i4')[0])
        if va + 5 + disp == target_va:
            hits.append(rva)

    print('调用点数量:', len(hits))
    methods = load_method_index()
    rvas = [m[0] for m in methods]
    import bisect
    for h in hits:
        i = bisect.bisect_right(rvas, h) - 1
        cls, sig = (methods[i][1], methods[i][2]) if i >= 0 else ('?', '?')
        print('  call @ RVA 0x%-8X  在 %s :: %s' % (h, cls, sig[:90]))

if __name__ == '__main__':
    main()
