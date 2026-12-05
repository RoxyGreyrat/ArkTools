// decode_test.cpp -- 校验 page_blob.h 的解码结果与 page.html 完全一致
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "panels/page_blob.h"

int main()
{
    const unsigned int n = kPageBlobLen;
    char *p = (char *)malloc((size_t)n + 1);
    for (unsigned int k = 0; k < n; ++k)
        p[k] = (char)(kPageBlob[k] ^ kPageKey[k % kPageKeyLen]);
    p[n] = 0;

    FILE *f = fopen("src/panels/page.html", "rb");
    if (!f) { printf("cannot open page.html\n"); return 2; }
    fseek(f, 0, SEEK_END);
    long fl = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *q = (char *)malloc((size_t)fl + 1);
    fread(q, 1, (size_t)fl, f);
    q[fl] = 0;
    fclose(f);

    printf("blob=%u file=%ld match=%s\n", n, fl, (n == (unsigned)fl && memcmp(p, q, n) == 0) ? "YES" : "NO");
    printf("head: %.60s\n", p);
    return (n == (unsigned)fl && memcmp(p, q, n) == 0) ? 0 : 1;
}
