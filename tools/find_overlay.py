# -*- coding: utf-8 -*-
# find_overlay.py -- 在 launcher 里找内嵌的映射器（第二个 MZ/PE 头）
import io, struct

p = r'E:\ark-test\tools\ArkTools_unstripped_backup.exe'
b = io.open(p, 'rb').read()
print('file size', len(b))

hits = []
i = 0
while True:
    i = b.find(b'MZ', i)
    if i < 0:
        break
    # 检查 PE 签名
    if i + 0x40 <= len(b):
        e_lfanew = struct.unpack_from('<I', b, i + 0x3C)[0]
        if 0 < e_lfanew < 0x400 and i + e_lfanew + 4 <= len(b):
            if b[i + e_lfanew:i + e_lfanew + 4] == b'PE\0\0':
                hits.append(i)
    i += 1

print('PE 头位置:', hits)
for h in hits[1:]:
    print('  内嵌 PE 起始 = 0x%X (%d)，大小约 %d 字节' % (h, h, len(b) - h))
