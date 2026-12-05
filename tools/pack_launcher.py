# -*- coding: utf-8 -*-
# 把 map_dll_x64.exe 追加到启动器后面并写尾部索引（FOOT_MAGIC "ARKMAP01" + off + size）
import struct, sys, os

base = sys.argv[1]
mapper = sys.argv[2]
out = sys.argv[3]

b = open(base, 'rb').read()
m = open(mapper, 'rb').read()
off = len(b)
data = b + m + b'ARKMAP01' + struct.pack('<QQ', off, len(m))
open(out, 'wb').write(data)
print('out=%s size=%d (base=%d mapper=%d off=%d)' % (out, len(data), len(b), len(m), off))
