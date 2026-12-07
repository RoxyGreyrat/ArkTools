// panels/visual_lab.cpp — 解锁高帧率 & 主界面场景 / UI 主题自由替换
// ============================================================================
// 约束（手动映射 DLL）：
//   · 无 STL、无 C++ 异常、无运行期初始化的函数内 static、零 .tls
//   · Application.set_targetFrameRate / QualitySettings.set_vSyncCount 不做 Detour
//     （其 prologue 含 test reg,reg），仅在游戏线程通过函数指针/ir::Invoke 写入
//   · 持久化到 arktools.ini [VisualLab] 节（局部更新，不动其它节）
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>

#include "il2cpp/il2cpp_runtime.h"
#include "core/log.h"
#include "core/reflect.h"
#include "core/gcobj.h"
#include "hook/il2cpp_hook.h"
#include "mod_config.h"
#include "panels/visual_lab.h"

/*@NSALIAS@*/namespace ir = il2cpp::runtime;

namespace
{

// ---------------------------------------------------------------- 基础辅助
static bool VPlausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

static bool VObjReadable(void *obj)
{
    if (!VPlausible(obj)) return false;
    void *klass = nullptr;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), obj, &klass, sizeof(klass), &got) ||
        got != sizeof(klass)) return false;
    if (!VPlausible(klass)) return false;
    void *vtable = nullptr;
    if (!ReadProcessMemory(GetCurrentProcess(), klass, &vtable, sizeof(vtable), &got) ||
        got != sizeof(vtable)) return false;
    return vtable != nullptr;
}

static void VTrim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

static bool VEqNoCase(const char *a, const char *b)
{
    if (!a || !b) return false;
    return _stricmp(a, b) == 0;
}

static int VJsonEsc(char *dst, int cap, const char *src)
{
    if (!dst || cap <= 0) return 0;
    int o = 0;
    if (src)
    {
        for (const unsigned char *p = (const unsigned char *)src; *p && o + 6 < cap; ++p)
        {
            unsigned char c = *p;
            if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
            else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
            else if (c == '\r') { dst[o++] = '\\'; dst[o++] = 'r'; }
            else if (c == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
            else if (c < 0x20) { continue; }
            else dst[o++] = (char)c;
        }
    }
    dst[o] = 0;
    return o;
}

static void VCsToUtf8(Il2CppString *s, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!VObjReadable(s)) return;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_string_length || !api.il2cpp_string_chars) return;
    const int32_t len = api.il2cpp_string_length(s);
    const Il2CppChar *chars = api.il2cpp_string_chars(s);
    if (len <= 0 || !chars || len > 8192) return;
    int w = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)chars, len, out, cap - 1, nullptr, nullptr);
    if (w < 0) w = 0;
    if (w >= cap) w = cap - 1;
    out[w] = 0;
}

static void VStripTags(const char *src, char *dst, int cap, int maxChars)
{
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src || !src[0]) return;
    int o = 0, chars = 0;
    bool inTag = false, lastSp = false;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 5 < cap;)
    {
        unsigned char c = *p;
        if (c == '<') { inTag = true; ++p; continue; }
        if (inTag) { if (c == '>') inTag = false; ++p; continue; }
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ')
        {
            if (o > 0 && !lastSp) { dst[o++] = ' '; ++chars; lastSp = true; }
            ++p;
            if (maxChars > 0 && chars >= maxChars) break;
            continue;
        }
        lastSp = false;
        int sl = 1;
        if ((c & 0xE0) == 0xC0) sl = 2;
        else if ((c & 0xF0) == 0xE0) sl = 3;
        else if ((c & 0xF8) == 0xF0) sl = 4;
        if (o + sl >= cap) break;
        bool ok = true;
        for (int k = 1; k < sl; ++k) if ((p[k] & 0xC0) != 0x80) { ok = false; break; }
        if (!ok) { ++p; continue; }
        for (int k = 0; k < sl; ++k) dst[o++] = (char)p[k];
        p += sl;
        ++chars;
        if (maxChars > 0 && chars >= maxChars) break;
    }
    while (o > 0 && dst[o - 1] == ' ') --o;
    dst[o] = 0;
}

static Il2CppString *VNewStr(const char *utf8)
{
    if (!utf8 || !ir::Api().il2cpp_string_new) return nullptr;
    return ir::Api().il2cpp_string_new(utf8);
}

static Il2CppClass *VFindClass(const char *fullName, const char *ns, const char *name)
{
    if (fullName)
    {
        if (const ArkClassEntry *e = ArkReflectFindClass(fullName))
            if (e->klass) return e->klass;
    }
    if (name)
    {
        if (const ArkClassEntry *e = ArkReflectFindClass(name))
            if (e->klass && (!ns || !e->ns || strcmp(e->ns, ns) == 0)) return e->klass;
    }
    Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
    if (img && ns && name) return ir::ClassFromNS(img, ns, name);
    return nullptr;
}

static void *VReadSingleton(Il2CppClass *klass)
{
    Il2CppApi &api = ir::Api();
    if (!klass || !api.il2cpp_class_get_parent || !api.il2cpp_class_get_field_from_name ||
        !api.il2cpp_field_static_get_value)
        return nullptr;
    for (Il2CppClass *k = api.il2cpp_class_get_parent(klass); k; k = api.il2cpp_class_get_parent(k))
    {
        FieldInfo *f = api.il2cpp_class_get_field_from_name(k, "s_instance");
        if (f)
        {
            void *inst = nullptr;
            api.il2cpp_field_static_get_value(f, &inst);
            if (VObjReadable(inst)) return inst;
        }
    }
    return nullptr;
}

static MethodInfo *VFindMethod(Il2CppClass *k, const char *name, int argc)
{
    Il2CppApi &api = ir::Api();
    if (!k || !name) return nullptr;
    if (!api.il2cpp_class_get_methods || !api.il2cpp_method_get_name || !api.il2cpp_method_get_param_count)
        return ir::ClassMethod(k, name, argc);
    for (Il2CppClass *c = k; c; c = api.il2cpp_class_get_parent ? api.il2cpp_class_get_parent(c) : nullptr)
    {
        void *it = nullptr;
        MethodInfo *m = nullptr;
        while ((m = api.il2cpp_class_get_methods(c, &it)) != nullptr)
        {
            const char *mn = api.il2cpp_method_get_name(m);
            if (!mn || strcmp(mn, name) != 0) continue;
            if (argc >= 0 && (int)api.il2cpp_method_get_param_count(m) != argc) continue;
            if (api.il2cpp_method_is_generic && api.il2cpp_method_is_generic(m)) continue;
            if (*(void **)m == nullptr) continue;
            return m;
        }
    }
    return nullptr;
}

static size_t VFieldOff(Il2CppClass *k, const char *name, size_t fallback)
{
    if (!k) return fallback;
    Il2CppClass *own = nullptr;
    FieldInfo *f = ArkReflectFindField(k, name, &own);
    if (!f || !ir::Api().il2cpp_field_get_offset) return fallback;
    return ir::Api().il2cpp_field_get_offset(f);
}

// ---------------------------------------------------------------- 数据结构与全局状态
#define VIS_BG_MAX    256
#define VIS_THEME_MAX 128

struct VisBgItem
{
    char id[64];
    char name[96];
    char desc[160];
    int  sortId;
};

struct VisThemeItem
{
    char id[64];
    char name[96];
    char desc[160];
    int  sortId;
};

static CRITICAL_SECTION g_visCs;
static volatile LONG    g_visCsInit = 0;
static volatile LONG    g_visIniLoaded = 0;

// 配置
static volatile LONG g_fpsOn = 0;
static volatile LONG g_fpsVal = 120;         // 0 = 无上限 (-1), 30~360
static volatile LONG g_fpsApplyReq = 0;
static volatile LONG g_fpsRestoreReq = 0;

static volatile LONG g_bgOn = 0;
static volatile LONG g_themeOn = 0;
static volatile LONG g_unlockPreview = 1;
static volatile LONG g_homeApplyReq = 0;
static char          g_bgId[64] = { 0 };
static char          g_themeId[64] = { 0 };

// 目录缓存
static VisBgItem    *g_bgs = nullptr;
static int           g_bgN = 0;
static VisThemeItem *g_themes = nullptr;
static int           g_themeN = 0;
static volatile LONG g_catLoaded = 0;

// FPS 句柄（不挂钩，直接调）
static void (*g_fnSetTargetFps)(int) = nullptr;
static void (*g_fnSetVSync)(int) = nullptr;

// 主界面挂钩与实时控制器
static Il2CppClass *g_kDisplayMetaDb = nullptr;
static Il2CppClass *g_kHomeCtrl      = nullptr;
static MethodInfo  *g_mLoadHomeBg    = nullptr;
static MethodInfo  *g_mLoadHomeTheme = nullptr;
static MethodInfo  *g_mNotifyActivate = nullptr;

static void        *g_origGetAppliedBg    = nullptr;
static void        *g_origGetAppliedTheme = nullptr;
static void        *g_origGetCurHomeBg    = nullptr;
static void        *g_origLoadHomeBg      = nullptr;
static void        *g_origLoadHomeTheme   = nullptr;
static void        *g_origBgUnlocked      = nullptr;
static void        *g_origThemeUnlocked   = nullptr;

static void        *g_homeCtrl = nullptr;
static unsigned int g_homeCtrlPin = 0;
static volatile LONG g_inSelfLoad = 0;

static void EnsureVisCs()
{
    if (InterlockedCompareExchange(&g_visCsInit, 1, 0) == 0)
        InitializeCriticalSection(&g_visCs);
}

static void VisLock()   { EnsureVisCs(); EnterCriticalSection(&g_visCs); }
static void VisUnlock() { LeaveCriticalSection(&g_visCs); }

// ---------------------------------------------------------------- INI 读写
static void VisIniWriteSection(const char *section, const char *body)
{
    if (!section || !section[0]) return;
    wchar_t wp[MAX_PATH] = { 0 };
    if (!ArkSettingsPathW(wp, MAX_PATH, L"arktools.ini")) return;

    char *keep = (char *)malloc(65536);
    if (!keep) return;
    keep[0] = 0;
    size_t ko = 0;
    bool skip = false;

    FILE *in = _wfopen(wp, L"rt");
    if (in)
    {
        char line[1024];
        while (fgets(line, sizeof(line), in))
        {
            const char *p = line;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '[')
            {
                char nm[64] = { 0 };
                const char *e = strchr(p, ']');
                size_t n = (e && e > p + 1) ? (size_t)(e - p - 1) : 0;
                if (n >= sizeof(nm)) n = sizeof(nm) - 1;
                if (n) memcpy(nm, p + 1, n);
                skip = !strcmp(nm, section);
                if (skip) continue;
            }
            if (skip) continue;
            const size_t ln = strlen(line);
            if (ko + ln + 1 < 65536) { memcpy(keep + ko, line, ln); ko += ln; keep[ko] = 0; }
        }
        fclose(in);
    }
    FILE *out = _wfopen(wp, L"wt");
    if (out)
    {
        if (ko)
        {
            fwrite(keep, 1, ko, out);
            if (keep[ko - 1] != '\n') fputc('\n', out);
        }
        fprintf(out, "[%s]\r\n", section);
        if (body && body[0]) fputs(body, out);
        fclose(out);
    }
    free(keep);
}

static void VisSaveIniLocked()
{
    char body[1024];
    snprintf(body, sizeof(body),
             "; ArkTools 帧率解锁与主界面场景/主题自定义\r\n"
             "fpsOn=%d\r\n"
             "fpsVal=%d\r\n"
             "bgOn=%d\r\n"
             "bgId=%s\r\n"
             "themeOn=%d\r\n"
             "themeId=%s\r\n"
             "unlockPreview=%d\r\n",
             g_fpsOn ? 1 : 0, (int)g_fpsVal,
             g_bgOn ? 1 : 0, g_bgId,
             g_themeOn ? 1 : 0, g_themeId,
             g_unlockPreview ? 1 : 0);
    VisIniWriteSection("VisualLab", body);
}

static void VisLoadIni()
{
    VisLock();
    if (InterlockedCompareExchange(&g_visIniLoaded, 1, 0) != 0)
    {
        VisUnlock();
        return;
    }
    wchar_t path[MAX_PATH] = { 0 };
    if (ArkSettingsPathW(path, MAX_PATH, L"arktools.ini"))
    {
        FILE *f = _wfopen(path, L"rt");
        if (f)
        {
            char sect[64] = { 0 };
            char line[512];
            while (fgets(line, sizeof(line), f))
            {
                char *p = line;
                while (*p == ' ' || *p == '\t') ++p;
                if (*p == 0 || *p == '\r' || *p == '\n' || *p == ';' || *p == '#') continue;
                if (*p == '[')
                {
                    char *close = strchr(p, ']');
                    const size_t n = close ? (size_t)(close - p - 1) : 0;
                    if (n > 0 && n < sizeof(sect)) { memcpy(sect, p + 1, n); sect[n] = 0; }
                    else sect[0] = 0;
                    continue;
                }
                if (!VEqNoCase(sect, "VisualLab")) continue;
                char *eq = strchr(p, '=');
                if (!eq) continue;
                *eq = 0;
                char *k = p, *v = eq + 1;
                VTrim(k); VTrim(v);
                if (!k[0]) continue;
                if (VEqNoCase(k, "fpsOn"))         { InterlockedExchange(&g_fpsOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (VEqNoCase(k, "fpsVal"))
                {
                    int x = atoi(v);
                    if (x != 0) { if (x < 30) x = 30; if (x > 360) x = 360; }
                    InterlockedExchange(&g_fpsVal, x);
                    continue;
                }
                if (VEqNoCase(k, "bgOn"))          { InterlockedExchange(&g_bgOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (VEqNoCase(k, "bgId"))          { snprintf(g_bgId, sizeof(g_bgId), "%s", v); continue; }
                if (VEqNoCase(k, "themeOn"))       { InterlockedExchange(&g_themeOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (VEqNoCase(k, "themeId"))       { snprintf(g_themeId, sizeof(g_themeId), "%s", v); continue; }
                if (VEqNoCase(k, "unlockPreview")) { InterlockedExchange(&g_unlockPreview, atoi(v) != 0 ? 1 : 0); continue; }
            }
            fclose(f);
        }
    }
    VisUnlock();
    if (g_fpsOn) InterlockedExchange(&g_fpsApplyReq, 1);
    Log("[vis] INI 已加载（fpsOn=%ld fps=%ld bgOn=%ld bg=%s themeOn=%ld theme=%s preview=%ld）",
        g_fpsOn, g_fpsVal, g_bgOn, g_bgId[0] ? g_bgId : "(none)",
        g_themeOn, g_themeId[0] ? g_themeId : "(none)", g_unlockPreview);
}

// ---------------------------------------------------------------- 目录加载（DisplayMetaDB）
static void EnsureCatalogLoaded()
{
    if (g_catLoaded) return;
    if (!g_kDisplayMetaDb) g_kDisplayMetaDb = VFindClass("Torappu.DisplayMetaDB", "Torappu", "DisplayMetaDB");
    void *db = VReadSingleton(g_kDisplayMetaDb);
    if (!VObjReadable(db)) return;

    // ConstTable<T>.m_data (+0x50 fallback)
    size_t offData = VFieldOff(g_kDisplayMetaDb, "m_data", 0x50);
    void *metaData = *(void **)((const char *)db + offData);
    if (!VObjReadable(metaData)) return;

    Il2CppClass *kMetaData = *(Il2CppClass **)metaData;
    size_t offHomeBgData = VFieldOff(kMetaData, "homeBackgroundData", 0x18);
    void *hbd = *(void **)((const char *)metaData + offHomeBgData);
    if (!VObjReadable(hbd)) return;

    Il2CppClass *kHbd = *(Il2CppClass **)hbd;
    size_t offBgList    = VFieldOff(kHbd, "homeBgDataList", 0x20);
    size_t offThemeList = VFieldOff(kHbd, "themeList", 0x30);

    void *bgList    = *(void **)((const char *)hbd + offBgList);
    void *themeList = *(void **)((const char *)hbd + offThemeList);

    VisBgItem *tmpBgs = (VisBgItem *)calloc(VIS_BG_MAX, sizeof(VisBgItem));
    VisThemeItem *tmpTms = (VisThemeItem *)calloc(VIS_THEME_MAX, sizeof(VisThemeItem));
    if (!tmpBgs || !tmpTms)
    {
        free(tmpBgs);
        free(tmpTms);
        return;
    }

    int bn = 0, tn = 0;

    auto readListArr = [](void *listObj, int &outN) -> void ** {
        outN = 0;
        if (!VObjReadable(listObj)) return nullptr;
        Il2CppClass *kl = *(Il2CppClass **)listObj;
        size_t oItems = VFieldOff(kl, "_items", 0x10);
        size_t oSize  = VFieldOff(kl, "_size", 0x18);
        void *arr = *(void **)((const char *)listObj + oItems);
        int sz = *(const int *)((const char *)listObj + oSize);
        if (!VObjReadable(arr) || sz <= 0) return nullptr;
        outN = sz;
        return (void **)((const char *)arr + 0x20);
    };

    int rawBgN = 0;
    void **bgPtrs = readListArr(bgList, rawBgN);
    if (bgPtrs && rawBgN > 0)
    {
        size_t oId = 0x10, oSort = 0x20, oName = 0x38, oDes = 0x40;
        bool offInited = false;
        for (int i = 0; i < rawBgN && bn < VIS_BG_MAX; ++i)
        {
            void *it = bgPtrs[i];
            if (!VObjReadable(it)) continue;
            if (!offInited)
            {
                Il2CppClass *ki = *(Il2CppClass **)it;
                oId   = VFieldOff(ki, "bgId", 0x10);
                oSort = VFieldOff(ki, "bgSortId", 0x20);
                oName = VFieldOff(ki, "bgName", 0x38);
                oDes  = VFieldOff(ki, "bgDes", 0x40);
                offInited = true;
            }
            VisBgItem &dst = tmpBgs[bn];
            VCsToUtf8(*(Il2CppString **)((const char *)it + oId), dst.id, sizeof(dst.id));
            if (!dst.id[0]) continue;
            char rawNm[160] = { 0 }, rawDs[256] = { 0 };
            VCsToUtf8(*(Il2CppString **)((const char *)it + oName), rawNm, sizeof(rawNm));
            VCsToUtf8(*(Il2CppString **)((const char *)it + oDes), rawDs, sizeof(rawDs));
            VStripTags(rawNm[0] ? rawNm : dst.id, dst.name, sizeof(dst.name), 40);
            VStripTags(rawDs, dst.desc, sizeof(dst.desc), 70);
            dst.sortId = *(const int *)((const char *)it + oSort);
            ++bn;
        }
    }

    int rawTmN = 0;
    void **tmPtrs = readListArr(themeList, rawTmN);
    if (tmPtrs && rawTmN > 0)
    {
        size_t oId = 0x10, oSort = 0x20, oName = 0x38, oDes = 0x40;
        bool offInited = false;
        for (int i = 0; i < rawTmN && tn < VIS_THEME_MAX; ++i)
        {
            void *it = tmPtrs[i];
            if (!VObjReadable(it)) continue;
            if (!offInited)
            {
                Il2CppClass *ki = *(Il2CppClass **)it;
                oId   = VFieldOff(ki, "id", 0x10);
                oSort = VFieldOff(ki, "sortId", 0x20);
                oName = VFieldOff(ki, "tmName", 0x38);
                oDes  = VFieldOff(ki, "tmDes", 0x40);
                offInited = true;
            }
            VisThemeItem &dst = tmpTms[tn];
            VCsToUtf8(*(Il2CppString **)((const char *)it + oId), dst.id, sizeof(dst.id));
            if (!dst.id[0]) continue;
            char rawNm[160] = { 0 }, rawDs[256] = { 0 };
            VCsToUtf8(*(Il2CppString **)((const char *)it + oName), rawNm, sizeof(rawNm));
            VCsToUtf8(*(Il2CppString **)((const char *)it + oDes), rawDs, sizeof(rawDs));
            VStripTags(rawNm[0] ? rawNm : dst.id, dst.name, sizeof(dst.name), 40);
            VStripTags(rawDs, dst.desc, sizeof(dst.desc), 70);
            dst.sortId = *(const int *)((const char *)it + oSort);
            ++tn;
        }
    }

    if (bn > 0 || tn > 0)
    {
        VisLock();
        free(g_bgs);    g_bgs = tmpBgs;    g_bgN = bn;
        free(g_themes); g_themes = tmpTms; g_themeN = tn;
        InterlockedExchange(&g_catLoaded, 1);
        VisUnlock();
        Log("[vis] 已加载主界面目录：背景=%d 主题=%d", bn, tn);
    }
    else
    {
        free(tmpBgs);
        free(tmpTms);
    }
}

// ---------------------------------------------------------------- Detours
static void CaptureHomeCtrl(void *ctrl)
{
    if (!VObjReadable(ctrl)) return;
    if (g_homeCtrl == ctrl) return;
    if (g_homeCtrlPin) { ArkGcUnpin(g_homeCtrlPin); g_homeCtrlPin = 0; }
    g_homeCtrl = ctrl;
    g_homeCtrlPin = ArkGcPin((Il2CppObject *)ctrl);
}

static bool HomeCtrlAlive()
{
    if (!VObjReadable(g_homeCtrl)) return false;
    void *nativePtr = *(void **)((const char *)g_homeCtrl + 0x10);
    return nativePtr != nullptr && (uintptr_t)nativePtr >= 0x10000;
}

static Il2CppString *DetourGetAppliedBg(void *mi)
{
    typedef Il2CppString *(*Fn)(void *);
    Fn orig = (Fn)g_origGetAppliedBg;
    if (g_bgOn)
    {
        char id[64] = { 0 };
        VisLock();
        snprintf(id, sizeof(id), "%s", g_bgId);
        VisUnlock();
        if (id[0])
        {
            Il2CppString *s = VNewStr(id);
            if (s) return s;
        }
    }
    return orig ? orig(mi) : nullptr;
}

static Il2CppString *DetourGetCurHomeBg(void *mi)
{
    typedef Il2CppString *(*Fn)(void *);
    Fn orig = (Fn)g_origGetCurHomeBg;
    if (g_bgOn)
    {
        char id[64] = { 0 };
        VisLock();
        snprintf(id, sizeof(id), "%s", g_bgId);
        VisUnlock();
        if (id[0])
        {
            Il2CppString *s = VNewStr(id);
            if (s) return s;
        }
    }
    return orig ? orig(mi) : nullptr;
}

static Il2CppString *DetourGetAppliedTheme(void *mi)
{
    typedef Il2CppString *(*Fn)(void *);
    Fn orig = (Fn)g_origGetAppliedTheme;
    if (g_themeOn)
    {
        char id[64] = { 0 };
        VisLock();
        snprintf(id, sizeof(id), "%s", g_themeId);
        VisUnlock();
        if (id[0])
        {
            Il2CppString *s = VNewStr(id);
            if (s) return s;
        }
    }
    return orig ? orig(mi) : nullptr;
}

static void DetourLoadHomeBg(void *self, Il2CppString *bgId, void *mi)
{
    typedef void (*Fn)(void *, Il2CppString *, void *);
    Fn orig = (Fn)g_origLoadHomeBg;
    CaptureHomeCtrl(self);
    if (!g_inSelfLoad && g_bgOn)
    {
        char id[64] = { 0 };
        VisLock();
        snprintf(id, sizeof(id), "%s", g_bgId);
        VisUnlock();
        if (id[0])
        {
            Il2CppString *s = VNewStr(id);
            if (s) bgId = s;
        }
    }
    if (orig) orig(self, bgId, mi);
}

static void DetourLoadHomeTheme(void *self, Il2CppString *themeId, void *mi)
{
    typedef void (*Fn)(void *, Il2CppString *, void *);
    Fn orig = (Fn)g_origLoadHomeTheme;
    CaptureHomeCtrl(self);
    if (!g_inSelfLoad && g_themeOn)
    {
        char id[64] = { 0 };
        VisLock();
        snprintf(id, sizeof(id), "%s", g_themeId);
        VisUnlock();
        if (id[0])
        {
            Il2CppString *s = VNewStr(id);
            if (s) themeId = s;
        }
    }
    if (orig) orig(self, themeId, mi);
}

static bool DetourBgUnlocked(void *self, void *mi)
{
    typedef bool (*Fn)(void *, void *);
    Fn orig = (Fn)g_origBgUnlocked;
    if (g_unlockPreview) return true;
    return orig ? orig(self, mi) : false;
}

static bool DetourThemeUnlocked(void *self, void *mi)
{
    typedef bool (*Fn)(void *, void *);
    Fn orig = (Fn)g_origThemeUnlocked;
    if (g_unlockPreview) return true;
    return orig ? orig(self, mi) : false;
}

static void ApplyFpsNow(bool on, int fpsVal)
{
    if (!g_fnSetTargetFps) return;
    if (on)
    {
        int tgt = (fpsVal <= 0) ? -1 : fpsVal;
        if (tgt > 0 && tgt < 30) tgt = 30;
        if (tgt > 360) tgt = 360;
        if (g_fnSetVSync) g_fnSetVSync(0);
        g_fnSetTargetFps(tgt);
    }
    else
    {
        if (g_fnSetVSync) g_fnSetVSync(1);
        g_fnSetTargetFps(60);
    }
}

static void ApplyHomeNowOnGameThread()
{
    if (!HomeCtrlAlive()) return;
    char bg[64] = { 0 }, tm[64] = { 0 };
    bool bOn = false, tOn = false;
    VisLock();
    bOn = (g_bgOn != 0);
    tOn = (g_themeOn != 0);
    snprintf(bg, sizeof(bg), "%s", g_bgId);
    snprintf(tm, sizeof(tm), "%s", g_themeId);
    VisUnlock();

    InterlockedExchange(&g_inSelfLoad, 1);
    if (g_mLoadHomeBg)
    {
        const char *useBg = (bOn && bg[0]) ? bg : nullptr;
        Il2CppString *sb = nullptr;
        if (useBg) sb = VNewStr(useBg);
        else if (g_origGetAppliedBg)
        {
            typedef Il2CppString *(*Fn)(void *);
            sb = ((Fn)g_origGetAppliedBg)(nullptr);
        }
        if (sb)
        {
            void *pa[1] = { sb };
            ir::Invoke(g_mLoadHomeBg, g_homeCtrl, pa);
        }
    }
    if (g_mLoadHomeTheme)
    {
        const char *useTm = (tOn && tm[0]) ? tm : nullptr;
        Il2CppString *st = nullptr;
        if (useTm) st = VNewStr(useTm);
        else if (g_origGetAppliedTheme)
        {
            typedef Il2CppString *(*Fn)(void *);
            st = ((Fn)g_origGetAppliedTheme)(nullptr);
        }
        if (st)
        {
            void *pa[1] = { st };
            ir::Invoke(g_mLoadHomeTheme, g_homeCtrl, pa);
        }
    }
    if (g_mNotifyActivate)
        ir::Invoke(g_mNotifyActivate, g_homeCtrl, nullptr);
    InterlockedExchange(&g_inSelfLoad, 0);
    Log("[vis] 已热切换主界面（bg=%s theme=%s）", bOn && bg[0] ? bg : "默认", tOn && tm[0] ? tm : "默认");
}

} // namespace

// ---------------------------------------------------------------- 对外生命周期
void ArkVisualReady()
{
    EnsureVisCs();
    VisLoadIni();

    HMODULE ga = GetModuleHandleA("GameAssembly.dll");
    Il2CppImage *uimg = ir::Image("UnityEngine.CoreModule.dll");
    if (uimg)
    {
        Il2CppClass *kApp  = ir::ClassFromNS(uimg, "UnityEngine", "Application");
        Il2CppClass *kQual = ir::ClassFromNS(uimg, "UnityEngine", "QualitySettings");
        MethodInfo *mFps = kApp  ? ir::ClassMethod(kApp, "set_targetFrameRate", 1) : nullptr;
        MethodInfo *mVs  = kQual ? ir::ClassMethod(kQual, "set_vSyncCount", 1) : nullptr;
        if (mFps && *(void **)mFps) g_fnSetTargetFps = (void (*)(int))(*(void **)mFps);
        if (mVs  && *(void **)mVs)  g_fnSetVSync     = (void (*)(int))(*(void **)mVs);
    }
    if (!g_fnSetTargetFps && ga) g_fnSetTargetFps = (void (*)(int))((char *)ga + 0x6E93B10);
    if (!g_fnSetVSync     && ga) g_fnSetVSync     = (void (*)(int))((char *)ga + 0x6EAB730);

    g_kDisplayMetaDb = VFindClass("Torappu.DisplayMetaDB", "Torappu", "DisplayMetaDB");
    g_kHomeCtrl      = VFindClass("Torappu.UI.Home.HomeDisplayController", "Torappu.UI.Home", "HomeDisplayController");

    Il2CppClass *kRotUtil  = VFindClass("Torappu.UI.Home.HomeCharRotationUtil", "Torappu.UI.Home", "HomeCharRotationUtil");
    Il2CppClass *kDataConv = VFindClass("Torappu.DataConvertUtil", "Torappu", "DataConvertUtil");
    Il2CppClass *kBgItem   = VFindClass("Torappu.UI.Home.HomeBackgroundItemModel", "Torappu.UI.Home", "HomeBackgroundItemModel");
    Il2CppClass *kTmItem   = VFindClass("Torappu.UI.Home.HomeThemeItemModel", "Torappu.UI.Home", "HomeThemeItemModel");

    auto hookM = [&](MethodInfo *m, uintptr_t rvaFb, void *detour, void **origOut) {
        void *fn = (m && *(void **)m) ? *(void **)m : (ga && rvaFb ? (void *)((char *)ga + rvaFb) : nullptr);
        if (fn && !*origOut) *origOut = il2cpp::hook::Detour(fn, detour);
    };

    if (kRotUtil)
    {
        hookM(VFindMethod(kRotUtil, "GetCurrentAppliedBackgroundId", 0), 0x1FB7390, (void *)DetourGetAppliedBg, &g_origGetAppliedBg);
        hookM(VFindMethod(kRotUtil, "GetCurrentAppliedThemeId", 0),      0x1FB75B0, (void *)DetourGetAppliedTheme, &g_origGetAppliedTheme);
    }
    if (kDataConv)
    {
        hookM(VFindMethod(kDataConv, "GetCurrentHomeBackgroundId", 0),   0x2796320, (void *)DetourGetCurHomeBg, &g_origGetCurHomeBg);
    }
    if (g_kHomeCtrl)
    {
        g_mLoadHomeBg     = VFindMethod(g_kHomeCtrl, "LoadHomeBackground", 1);
        g_mLoadHomeTheme  = VFindMethod(g_kHomeCtrl, "LoadHomeTheme", 1);
        g_mNotifyActivate = VFindMethod(g_kHomeCtrl, "NotifyActivateDisplay", 0);
        hookM(g_mLoadHomeBg,    0x1F7BF50, (void *)DetourLoadHomeBg,    &g_origLoadHomeBg);
        hookM(g_mLoadHomeTheme, 0x1F7C140, (void *)DetourLoadHomeTheme, &g_origLoadHomeTheme);
    }
    if (kBgItem)
        hookM(VFindMethod(kBgItem, "get_isUnlocked", 0), 0x1FC68E0, (void *)DetourBgUnlocked, &g_origBgUnlocked);
    if (kTmItem)
        hookM(VFindMethod(kTmItem, "get_isUnlocked", 0), 0x1FE85A0, (void *)DetourThemeUnlocked, &g_origThemeUnlocked);

    Log("[vis] 就绪 fpsFn=%p vsyncFn=%p hooks=(bg=%p tm=%p curBg=%p loadBg=%p loadTm=%p ulk=%p/%p)",
        (void *)g_fnSetTargetFps, (void *)g_fnSetVSync,
        g_origGetAppliedBg, g_origGetAppliedTheme, g_origGetCurHomeBg,
        g_origLoadHomeBg, g_origLoadHomeTheme, g_origBgUnlocked, g_origThemeUnlocked);
}

void ArkVisualTick()
{
    if (!g_catLoaded) EnsureCatalogLoaded();
}

void ArkVisualPump()
{
    if (InterlockedExchange(&g_fpsRestoreReq, 0))
        ApplyFpsNow(false, 60);
    if (InterlockedExchange(&g_fpsApplyReq, 0))
        ApplyFpsNow(g_fpsOn != 0, (int)g_fpsVal);

    if (g_fpsOn)
    {
        static unsigned long s_lastFpsTick = 0;
        const unsigned long now = GetTickCount();
        if (now - s_lastFpsTick > 2500)
        {
            s_lastFpsTick = now;
            ApplyFpsNow(true, (int)g_fpsVal);
        }
    }

    if (InterlockedExchange(&g_homeApplyReq, 0))
        ApplyHomeNowOnGameThread();
}

// ---------------------------------------------------------------- Web API
int ArkWebVisStateJson(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    char bg[64] = { 0 }, tm[64] = { 0 }, ebg[128] = { 0 }, etm[128] = { 0 };
    bool bOn = false, tOn = false, up = false, fOn = false, cat = false, ctrlAlive = false;
    int fVal = 120, bgN = 0, tmN = 0;

    VisLock();
    fOn = (g_fpsOn != 0);
    fVal = (int)g_fpsVal;
    bOn = (g_bgOn != 0);
    tOn = (g_themeOn != 0);
    up  = (g_unlockPreview != 0);
    snprintf(bg, sizeof(bg), "%s", g_bgId);
    snprintf(tm, sizeof(tm), "%s", g_themeId);
    cat = (g_catLoaded != 0);
    bgN = g_bgN;
    tmN = g_themeN;
    VisUnlock();
    ctrlAlive = HomeCtrlAlive();

    VJsonEsc(ebg, sizeof(ebg), bg);
    VJsonEsc(etm, sizeof(etm), tm);
    return snprintf(out, (size_t)cap,
        "{\"fpsOn\":%d,\"fpsVal\":%d,\"bgOn\":%d,\"bgId\":\"%s\","
        "\"themeOn\":%d,\"themeId\":\"%s\",\"unlockPreview\":%d,"
        "\"catLoaded\":%d,\"bgCount\":%d,\"themeCount\":%d,\"homeLive\":%d}",
        fOn ? 1 : 0, fVal, bOn ? 1 : 0, ebg,
        tOn ? 1 : 0, etm, up ? 1 : 0,
        cat ? 1 : 0, bgN, tmN, ctrlAlive ? 1 : 0);
}

int ArkWebVisCatalogJson(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    if (!g_catLoaded) EnsureCatalogLoaded();

    VisLock();
    int o = 0;
    o += snprintf(out + o, (size_t)(cap - o), "{\"loaded\":%d,\"bgs\":[", g_catLoaded ? 1 : 0);
    for (int i = 0; i < g_bgN && o + 320 < cap; ++i)
    {
        char eid[128], enm[192], eds[320];
        VJsonEsc(eid, sizeof(eid), g_bgs[i].id);
        VJsonEsc(enm, sizeof(enm), g_bgs[i].name);
        VJsonEsc(eds, sizeof(eds), g_bgs[i].desc);
        o += snprintf(out + o, (size_t)(cap - o), "%s{\"id\":\"%s\",\"name\":\"%s\",\"desc\":\"%s\",\"sort\":%d}",
                      i ? "," : "", eid, enm, eds, g_bgs[i].sortId);
    }
    o += snprintf(out + o, (size_t)(cap - o), "],\"themes\":[");
    for (int i = 0; i < g_themeN && o + 320 < cap; ++i)
    {
        char eid[128], enm[192], eds[320];
        VJsonEsc(eid, sizeof(eid), g_themes[i].id);
        VJsonEsc(enm, sizeof(enm), g_themes[i].name);
        VJsonEsc(eds, sizeof(eds), g_themes[i].desc);
        o += snprintf(out + o, (size_t)(cap - o), "%s{\"id\":\"%s\",\"name\":\"%s\",\"desc\":\"%s\",\"sort\":%d}",
                      i ? "," : "", eid, enm, eds, g_themes[i].sortId);
    }
    o += snprintf(out + o, (size_t)(cap - o), "]}");
    VisUnlock();
    return o;
}

int ArkWebVisSetFps(int on, int fpsVal, char *out, int cap)
{
    VisLock();
    if (on >= 0) InterlockedExchange(&g_fpsOn, on ? 1 : 0);
    if (fpsVal >= 0)
    {
        int x = fpsVal;
        if (x != 0) { if (x < 30) x = 30; if (x > 360) x = 360; }
        InterlockedExchange(&g_fpsVal, x);
    }
    VisSaveIniLocked();
    const bool en = (g_fpsOn != 0);
    VisUnlock();

    if (en) InterlockedExchange(&g_fpsApplyReq, 1);
    else    InterlockedExchange(&g_fpsRestoreReq, 1);
    return ArkWebVisStateJson(out, cap);
}

int ArkWebVisSetHome(int bgOn, const char *bgId, int themeOn, const char *themeId,
                     int unlockPreview, int applyNow, char *out, int cap)
{
    VisLock();
    if (bgOn >= 0) InterlockedExchange(&g_bgOn, bgOn ? 1 : 0);
    if (bgId && bgId[0] != (char)0x7F)
    {
        if (!strcmp(bgId, "__clear__")) g_bgId[0] = 0;
        else if (bgId[0]) snprintf(g_bgId, sizeof(g_bgId), "%s", bgId);
    }
    if (themeOn >= 0) InterlockedExchange(&g_themeOn, themeOn ? 1 : 0);
    if (themeId && themeId[0] != (char)0x7F)
    {
        if (!strcmp(themeId, "__clear__")) g_themeId[0] = 0;
        else if (themeId[0]) snprintf(g_themeId, sizeof(g_themeId), "%s", themeId);
    }
    if (unlockPreview >= 0) InterlockedExchange(&g_unlockPreview, unlockPreview ? 1 : 0);
    VisSaveIniLocked();
    VisUnlock();

    if (applyNow) InterlockedExchange(&g_homeApplyReq, 1);
    return ArkWebVisStateJson(out, cap);
}
