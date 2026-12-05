# -*- coding: utf-8 -*-
# swap_page.py -- 把 deploy_web.cpp 里内嵌的 R"HTML(...)HTML" 换成解码 page_blob.h 的实现
import io, re, sys

P = r'E:\ark-test\ArkTools\src\panels\deploy_web.cpp'
t = io.open(P, encoding='utf-8', errors='replace').read()

start_marker = 'static const char *MobileHtml()'
i = t.find(start_marker)
if i < 0:
    print('找不到 MobileHtml()'); sys.exit(1)

# 函数体结束：从 i 开始找到第一个 "\n    return h;\n}"
j = t.find('\n    return h;\n}', i)
if j < 0:
    print('找不到函数结尾 return h; }'); sys.exit(1)
j += len('\n    return h;\n}')

NEW = '''#include "panels/page_blob.h"

// 页面正文放在 src/panels/page.html，构建前由 tools/pack_page.py 打包成
// page_blob.h（XOR 混淆的字节数组）。成品 DLL 里不再有可直接阅读的 HTML/JS，
// 运行时解码一次并缓存，行为与直接内嵌字符串完全一致。
static const char *MobileHtml()
{
    static char *s_page = nullptr;
    if (!s_page)
    {
        const unsigned int n = kPageBlobLen;
        s_page = (char *)malloc((size_t)n + 1);
        if (!s_page) return "";
        for (unsigned int k = 0; k < n; ++k)
            s_page[k] = (char)(kPageBlob[k] ^ kPageKey[k % kPageKeyLen]);
        s_page[n] = 0;
    }
    return s_page;
}'''

t2 = t[:i] + NEW + t[j:]
io.open(P, 'w', encoding='utf-8', newline='').write(t2)
print('replaced %d bytes with %d bytes' % (j - i, len(NEW)))
