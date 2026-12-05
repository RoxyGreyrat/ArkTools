# -*- coding: utf-8 -*-
# pack_page.py -- 把 src/panels/page.html 打包成 XOR 混淆的 C 头文件
#
#   page.html  --(本脚本)-->  page_blob.h  --(编译)-->  arktools.dll
#
# 目的：成品 DLL 里不再有可直接阅读的 HTML/JS（接口列表、UI 结构、控件 id 全部消失），
#       运行时由 deploy_web.cpp 解码一次后照常返回。对功能零影响。
#
# 用法：python tools/pack_page.py [检查模式]
#   检查模式（加 --verify）会把生成的 blob 解回来和 page.html 逐字节比对。
import io, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)                     # ...\ArkTools
SRC  = os.path.join(ROOT, 'src', 'panels', 'page.html')
OUT  = os.path.join(ROOT, 'src', 'panels', 'page_blob.h')

# 必须是 0x01..0xFF 内的非零字节；改这里要和 deploy_web.cpp 的 kPageKey 一致
KEY = bytes([0x37, 0xA9, 0x5C, 0xE1, 0x0D, 0x72, 0xBE, 0x44,
             0x9F, 0x18, 0xC3, 0x6A, 0x25, 0xD8, 0x81, 0x4E])

def encode(data: bytes) -> bytes:
    return bytes(b ^ KEY[i % len(KEY)] for i, b in enumerate(data))

def decode(data: bytes) -> bytes:
    return bytes(b ^ KEY[i % len(KEY)] for i, b in enumerate(data))

def main():
    with io.open(SRC, 'rb') as f:
        page = f.read()
    blob = encode(page)

    if '--verify' in sys.argv:
        back = decode(blob)
        print('page bytes:', len(page), 'identical:', back == page)
        if back != page:
            sys.exit(1)
        return

    lines = []
    lines.append('// page_blob.h -- 由 tools/pack_page.py 自动生成，不要手改')
    lines.append('// 源文件: src/panels/page.html   xor-key 见脚本 KEY 与 deploy_web.cpp kPageKey')
    lines.append('#pragma once')
    lines.append('')
    lines.append('static const unsigned char kPageKey[] = { %s };' %
                 ', '.join('0x%02X' % b for b in KEY))
    lines.append('static const unsigned int kPageKeyLen = %d;' % len(KEY))
    lines.append('static const unsigned int kPageBlobLen = %d;' % len(blob))
    lines.append('static const unsigned char kPageBlob[] = {')
    for i in range(0, len(blob), 16):
        chunk = blob[i:i + 16]
        lines.append('    ' + ', '.join('0x%02X' % b for b in chunk) + ',')
    lines.append('};')
    lines.append('')

    with io.open(OUT, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines))
    print('written %s  (%d bytes page -> %d bytes blob)' % (OUT, len(page), len(blob)))

if __name__ == '__main__':
    main()
