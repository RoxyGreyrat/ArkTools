# -*- coding: utf-8 -*-
# strip_keep_mapper.py -- 去符号但保留内嵌映射器
#
# 背景：launcher 把 map_dll_x64.exe 以**固定偏移 0x2175E(137054)** 内嵌在 exe 尾部。
#       直接 strip 会把后面整段截掉（符号表 + 内嵌映射器一起没了）→ 启动时报
#       「未找到内置映射器」。
# 做法：取 strip 后的 PE，零填充到 0x2175E，再把原始映射器整段接回去。
#       这样文件总大小与原版完全一致，映射器偏移也不变。
import io, struct

SRC = r'E:\ark-test\tools\ArkTools_unstripped_backup.exe'
DL  = r'E:\ark-test\tools\ArkTools_stripped_keepmz.exe'

MAP_OFF = 0x2175E

orig = io.open(SRC, 'rb').read()
mapper = orig[MAP_OFF:]
print('原文件 %d 字节，内嵌映射器 %d 字节 @0x%X' % (len(orig), len(mapper), MAP_OFF))

# 用 strip 后的 PE 头/节区（体积 = 节区结束对齐后的 0x15C00）
head_len = 0x15C00
head = io.open(r'E:\ark-test\tools\_stripped_head.bin', 'rb').read()
assert len(head) == head_len, '剥离头大小不符: %d' % len(head)

out = bytearray(head)
if len(out) < MAP_OFF:
    out += b'\0' * (MAP_OFF - len(out))
out += mapper

io.open(DL, 'wb').write(bytes(out))
print('输出 %s : %d 字节（应与原文件相同）' % (DL, len(out)))

# 校验内嵌映射器位置
b = bytes(out)
e_lfanew = struct.unpack_from('<I', b, MAP_OFF + 0x3C)[0]
sig = b[MAP_OFF + e_lfanew:MAP_OFF + e_lfanew + 4]
print('偏移处 PE 签名:', sig, 'OK' if sig == b'PE\0\0' else 'BAD')
print('总大小一致:', len(out) == len(orig))
