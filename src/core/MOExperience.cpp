/* MOExperience.cpp - DLL 协调层: 把各模块挂到引擎时序点上。
 *   prepare 0x4F42F0 (每循环) -> 各模块 *_Poll
 *   Draw    0x5D4A94 (每帧)   -> 各模块 *_Draw
 * 裸钩铁律: 操作数只许 "m" 禁止 "r" ("r" 会在 pushal 前占 ecx/edx 盖活寄存器)。
 * 函数体中间的钩不能按入口钩读栈参 (栈上是外层帧槽); 入口 eax 用 [esp+0x1C] 取。
 */

#include <windows.h>
#include "EngineAddr.h"
#include "GdiText.h"
#include "Icon.h"
#include "FullMap.h"
#include "OrderUtil.h"
#include "VecText.h"
#include "AirWay.h"
#include "Aggressive.h"
#include "BuildAlly.h"
#include "BuildQueue.h"
#include "ChatEdit.h"
#include "CrateIcon.h"
#include "DeployPreview.h"
#include "Favorite.h"
#include "FuzzyAttack.h"
#include "AttackMove.h"
#include "MindSelect.h"
#include "MsgText.h"
#include "Observer.h"
#include "OrderThrottle.h"
#include "PatrolCircle.h"
#include "PlaceScatter.h"
#include "PowerDisplay.h"
#include "RallyPath.h"
#include "RepairAll.h"
#include "SideScroll.h"
#include "SmartArea.h"
#include "SmartOrder.h"
#include "SWSBar.h"
#include "SWPanel.h"
#include "TreeChop.h"
#include "WaypointCap.h"
#include "BeaconSP.h"
#include "BeaconCap.h"
#include "MegaListCap.h"
#include "WeaponRange.h"
#include "ScaleBar.h"
#include "PauseView.h"
#include "FrameCap.h"
#include "Shot.h"
#include "SaveShot.h"
#include "SelPoolCap.h"
#include "PiP.h"
#include "Weather.h"
#include "EscMenu.h"
#include "SidebarSkin.h"
#include "PvpNotice.h"
#include "LightingPreset.h"
#include "UnitPanel.h"
#include "MOExperience.h"
#include "MOEVersion.h"

/* ---------------- 地址 ---------------- */

#define ADDR_AFTER_MSGLIST_DRAW  0x005D4A9Bu
#define ADDR_SKIP_SCROLL_SIDEBAR 0x00533FC3u

#define OFF_REG_ECX              0x20

/* ---------------- 初始化 ---------------- */

static int g_InitDone = 0;
static int g_MouseHookDone = 0;   /* 鼠标虚表钩装上置 1 (只 0->1) */

/* 宿主守卫: 非游戏 exe 不装钩 (引擎地址在别进程是别的数据)。
 * 只按 basename 判别, 不校验 exeCRC —— 换壳/重打包变体 (经典 gamemd.exe 与
 * CnCNet 的 gamemd-spawn.exe) CRC 不同但引擎映像一致、功能相同, 名字判别足够
 * (与 AutoLoadDev 同策略, 见其 notes/HANDBOOK.md §1)。 */
static int g_HostChecked = 0;
static int g_HostOk = 0;

static int MOE_HostIsGame(void)
{
    /* 名字 + 长度 (不用 strlen 习语: -nostdlib 下 GCC 会把它变成 strlen 调用)。 */
    static const struct { const char* name; DWORD len; } kWant[] =
    {
        { "gamemd.exe",       10 },
        { "gamemd-spawn.exe", 16 },
    };
    char pb[260];
    DWORD n, i, base, blen, k, w;
    if (g_HostChecked) return g_HostOk;
    g_HostChecked = 1;
    g_HostOk = 0;
    n = GetModuleFileNameA(NULL, pb, (DWORD)sizeof(pb));
    if (n == 0 || n >= (DWORD)sizeof(pb)) return 0;
    pb[n] = 0;
    i = n;
    while (i > 0 && pb[i - 1] != '\\' && pb[i - 1] != '/' && pb[i - 1] != ':') i--;
    base = i;
    blen = n - base;
    for (w = 0; w < (DWORD)(sizeof(kWant) / sizeof(kWant[0])); w++)
    {
        if (blen != kWant[w].len) continue;
        for (k = 0; k < kWant[w].len; k++)
        {
            char a = pb[base + k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
            if (a != kWant[w].name[k]) break;
        }
        if (k == kWant[w].len) { g_HostOk = 1; return 1; }
    }
    return 0;
}

/* host 一行 (start 之前打, 双进程各留一行, 下次直接按 pid 区分):
 * moe: host Syringe.exe pid=2668 not gamemd, skipped
 * moe: host gamemd.exe pid=12976 (只记文件名, 路径太长不记)。 */
static void MOE_LogHost(void)
{
    char pb[260], buf[512], b1[16];
    unsigned p = 0, i;
    DWORD n = GetModuleFileNameA(NULL, pb, (DWORD)sizeof(pb));
    if (n == 0 || n >= (DWORD)sizeof(pb)) pb[0] = 0;
    else pb[n] = 0;
    i = n;
    while (i > 0 && pb[i - 1] != '\\' && pb[i - 1] != '/' && pb[i - 1] != ':') i--;
    p = AppendCStr(buf, p, "moe: host ", sizeof(buf));
    p = AppendCStr(buf, p, pb + i, sizeof(buf));
    p = AppendCStr(buf, p, " pid=", sizeof(buf));
    UtoA((unsigned)GetCurrentProcessId(), b1);
    p = AppendCStr(buf, p, b1, sizeof(buf));
    if (!MOE_HostIsGame())
        p = AppendCStr(buf, p, " not gamemd, skipped", sizeof(buf));
    LogLine(buf);
}

/* ---------------- 轮转时保留崩溃现场 ----------------
 * 崩溃记录只写 MOExperience.log 这一个文件。轮转按体积截断, 但那段现场是"这次
 * 为什么崩"的唯一证据, 截掉就没有第二份了 —— 截断前先把它抄出来, 截断后原样写到
 * 新日志开头。
 *
 * 要全文扫, 不能只看末尾: 崩溃之后往往还有别的会话在往同一个文件里写 (这次崩完
 * 文件还没到 MaxKB, 下次启动不会轮转), 块早就被推到中段去了。 */
#define GT_CRASH_MARK   "CRASH: ===="
#define GT_CRASH_NAMELEN 11u
#define GT_CRASH_KEEP   16384u   /* 一段现场只有几 KB; 超过这个量就没抄全 */
#define GT_SCAN_WIN     8192u
#define GT_SCAN_OVER    16u      /* 相邻窗口重叠: 标记跨窗口边界也能命中 */

/* s 是否正好以块首标记开头。 */
static int GtCrashMarkAt(const char* s)
{
    unsigned k;
    for (k = 0; k < GT_CRASH_NAMELEN; k++)
        if (s[k] != GT_CRASH_MARK[k]) return 0;
    return 1;
}

/* 认一整行: 崩溃块里每行都以 "CRASH:" 或 "MOE:" 开头, 之外的第一个行首就是块尾
 * (崩溃后进程不会再写日志, 后面必然已是别的会话)。 */
static int GtCrashLine(const char* s, unsigned n)
{
    if (n >= 6 && s[0] == 'C' && s[1] == 'R' && s[2] == 'A' && s[3] == 'S' &&
        s[4] == 'H' && s[5] == ':') return 1;
    if (n >= 4 && s[0] == 'M' && s[1] == 'O' && s[2] == 'E' && s[3] == ':') return 1;
    return 0;
}

/* 取日志里最后一个崩溃块 (返回字节数, 0=没有)。块首必须落在行首: 崩溃处理把它
 * 写成整段的第一行, 认错行等于抄出一堆无关文本。 */
static unsigned GtKeepCrash(char* out, unsigned cap)
{
    static char win[GT_SCAN_WIN];
    HANDLE h;
    unsigned base = 0, mark = 0, n = 0;
    h = CreateFileA(g_LogPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    for (;;)
    {
        DWORD got = 0, i;
        SetFilePointer(h, (LONG)base, NULL, FILE_BEGIN);
        if (!ReadFile(h, win, GT_SCAN_WIN, &got, NULL) || got == 0) break;
        /* 上界用 < : 标记从 i+1 起算, 必须整段落在 got 之内。 */
        for (i = 0; i + GT_CRASH_NAMELEN < got; i++)
            if (win[i] == 10 && GtCrashMarkAt(win + i + 1)) mark = base + i + 1;
        if (got < GT_SCAN_WIN) break;
        base += GT_SCAN_WIN - GT_SCAN_OVER;
    }
    if (mark)
    {
        DWORD got = 0;
        SetFilePointer(h, (LONG)mark, NULL, FILE_BEGIN);
        if (ReadFile(h, out, cap, &got, NULL)) n = got;
        /* 末尾可能停在半行上: 退到最后一个换行 (含), 免得新日志以半句开头。 */
        while (n > 0 && out[n - 1] != 10) n--;
        /* 只留崩溃块本身, 后面的会话内容不跟着搬。 */
        {
            unsigned i = 0;
            while (i < n)
            {
                unsigned j = i, len;
                while (j < n && out[j] != 10) j++;
                len = j - i;
                if (!GtCrashLine(out + i, len)) { n = i; break; }
                i = j + 1;
            }
        }
    }
    CloseHandle(h);
    return n;
}

/* 日志打开 + 启动轮转 ([Log] MaxKB, 默认 500, <=0 不限)。
 * 幂等, 每进程只执行一次。超限先截断 (占着也能清), 不行再删, 都不行就续写。 */
#define MOE_LOG_MAXKB_DEF 500
#define MOE_LOG_MAXKB_MAX 1048576u

void GtEnsureLog(void)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    static char keep[GT_CRASH_KEEP];
    unsigned keepN = 0;
    int maxKB, rotated = 0;
    unsigned limit;
    if (g_Log) return;
    BuildPaths();
    maxKB = GetPrivateProfileIntA("Log", "MaxKB", MOE_LOG_MAXKB_DEF, g_IniPath);
    if (maxKB <= 0) limit = 0;
    else
    {
        if ((unsigned)maxKB > MOE_LOG_MAXKB_MAX) maxKB = (int)MOE_LOG_MAXKB_MAX;
        limit = (unsigned)maxKB * 1024u;
    }
    /* 只有游戏宿主轮转: Syringe 进程与 gamemd 几乎同时进 DllMain, 两边都截断会把
     * 对方刚写回的现场抹掉 (见 GtKeepCrash)。非游戏宿主只按需创建/追写。 */
    if (limit > 0 && MOE_HostIsGame() &&
        GetFileAttributesExA(g_LogPath, GetFileExInfoStandard, &fa) &&
        !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        (fa.nFileSizeHigh > 0 || fa.nFileSizeLow > limit))
    {
        HANDLE h;
        keepN = GtKeepCrash(keep, sizeof(keep));   /* 截断前先抄走现场 */
        h = CreateFileA(g_LogPath, GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); rotated = 1; }
        else if (DeleteFileA(g_LogPath)) rotated = 1;
        else keepN = 0;   /* 没截掉, 现场本来就在文件里 */
    }
    g_Log = CreateFileA(g_LogPath, FILE_APPEND_DATA,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_Log == INVALID_HANDLE_VALUE) g_Log = NULL;
    if (rotated && g_Log)
    {
        char rb[64], n1[16];
        unsigned q = AppendCStr(rb, 0, "log: cleared (exceeded ", sizeof(rb));
        UtoA((unsigned)maxKB, n1);
        q = AppendCStr(rb, q, n1, sizeof(rb));
        AppendCStr(rb, q, "KB)", sizeof(rb));
        LogLine(rb);
        if (keepN)
        {
            DWORD w = 0;
            SetFilePointer(g_Log, 0, NULL, FILE_END);
            WriteFile(g_Log, keep, keepN, &w, NULL);
        }
    }
}

/* 崩溃定位: 各入口写阶段 id, 崩溃处理打阶段名 + 栈快照 (见 .h)。 */
volatile unsigned g_MoePhase = MP_NONE;

/* 阶段历史环: 最近 8 次 (id, 时刻), 崩溃时倒着打出来并标出距崩溃的毫秒。
 * 单看 g_MoePhase 没有意义 —— 它在帧末被清, 崩在没标注的地方时只剩残值。
 * 时刻用 GetTickCount (ms): 崩溃现场不能再调引擎时钟。 */
#define MP_HIST 8
static volatile unsigned s_PhaseId[MP_HIST];
static volatile unsigned s_PhaseAt[MP_HIST];
static volatile unsigned s_PhaseSeq;

static const char* const k_PhaseName[] =
{
    "-", "poll", "applyview", "msgdraw", "uilayers", "comp-magnify", "blitsidebar",
    "tip-pre", "paintvoid", "zbuf", "surfaceswap"
};
#define MP_COUNT ((int)(sizeof(k_PhaseName) / sizeof(k_PhaseName[0])))

const char* MOE_PhaseName(unsigned id)
{
    if ((int)id < 0 || (int)id >= MP_COUNT) return "?";
    return k_PhaseName[id];
}

void MOE_SetPhase(unsigned id)
{
    unsigned k;
    g_MoePhase = id;
    if (id == MP_NONE) return;   /* 清标记不进历史: 否则每帧一条 "-" 把真历史冲光 */
    k = s_PhaseSeq % MP_HIST;
    s_PhaseAt[k] = (unsigned)GetTickCount();
    s_PhaseId[k] = id;           /* id 最后写: 序号前进即代表这一格已成对写好 */
    s_PhaseSeq = s_PhaseSeq + 1;
}

/* 取第 back 条历史 (back=0 最新)。写过返回 1, 还没写过返回 0; *at 为 ms 时刻。 */
int MOE_PhaseHist(int back, unsigned* id, unsigned* at)
{
    unsigned seq = s_PhaseSeq;
    unsigned idx;
    if (back < 0 || (unsigned)back >= seq || (unsigned)back >= MP_HIST) return 0;
    idx = (seq - 1u - (unsigned)back) % MP_HIST;
    if (id) *id = s_PhaseId[idx];
    if (at) *at = s_PhaseAt[idx];
    return 1;
}

void MOE_EnsureInit(void)
{
    char buf[128], b1[16];
    unsigned p;
    if (g_InitDone) return;
    g_InitDone = 1;
    GtEnsureLog();
    Perf_EnsureInit();   /* [Log] Perf=1: 帧内耗时探针 (定位掉帧), 默认关 */
    if (!g_Log) return;
    if (!MOE_HostIsGame()) return;   /* 非游戏宿主: MOE_LogHost 已留带 skipped 的行, 这里不再初始化各模块 */
    LogLine("=====");
    p = AppendCStr(buf, 0, "MOExperience ", sizeof(buf));
    p = AppendCStr(buf, p, MOE_VERSION, sizeof(buf));
    p = AppendCStr(buf, p, " start pid=", sizeof(buf));
    UtoA((unsigned)GetCurrentProcessId(), b1);
    p = AppendCStr(buf, p, b1, sizeof(buf));
    LogLine(buf);
    /* 各模块首次载入 (各自打自己的 ini 节, 幂等) */
    VecText_EnsureInit();
    MsgText_EnsureInit();
    SWPanel_EnsureInit();
    PowerDisplay_EnsureInit();
    FM_EnsureInit();
    SB_EnsureInit();   /* 底栏: 读 [BottomBar] (缩放档位/几何); ScaleEnable=0 时缩放空转 */
    PV_EnsureInit();   /* 底栏: 读 [BottomBar] (暂停按钮 PauseEnable/PauseHotkey) */
    FrameCap_EnsureInit(); /* 限帧: 读 [FrameCap], 并挂 PeekMessageA 导入表钩 */
    PiP_EnsureInit();  /* 画中画: 读 [PiP] (第二摄像机小窗) */
    SidebarSkin_EnsureInit(); /* 阵营 UI 皮肤: 读 [Sidebar] SkinSide */
    EscMenu_EnsureInit(); /* ESC 菜单自定义页: 读 [EscMenu] */
    PvpNotice_EnsureInit(); /* 无 AI 对局自动聊天声明: 选文本 (硬编码, 无配置) */
    SaveShot_EnsureInit();  /* 存档缩略图: 读 [SaveShot] */
}

/* ---------------- 渲染回退原因统计 ----------------
 * kind 0=矢量成功 1=无可见行 2=GDI失败 3=尺寸异常 4=Lock失败 5=无画布 */
static unsigned g_StVec = 0, g_StEmpty = 0, g_StGdi = 0;
static unsigned g_StDims = 0, g_StLock = 0, g_StSurf = 0;
static unsigned g_StLastFrame = 0;

static void StatTick(unsigned frame, int kind)
{
    if (kind == 0) g_StVec++;
    else if (kind == 1) g_StEmpty++;
    else if (kind == 2) g_StGdi++;
    else if (kind == 3) g_StDims++;
    else if (kind == 4) g_StLock++;
    else g_StSurf++;
    if (frame - g_StLastFrame < 1800) return;
    g_StLastFrame = frame;
    /* 只在真发生回退时记一行: 全 0 = 矢量渲染一路正常, 没有信息量。 */
    if (g_StEmpty | g_StGdi | g_StDims | g_StLock | g_StSurf)
    {
        char b1[16], b2[16], b3[16], b4[16], b5[16], buf[256];
        unsigned p = 0;
        p = AppendCStr(buf, p, "stat: vec=", sizeof(buf));
        p += UtoA(g_StVec, buf + p);
        p = AppendCStr(buf, p, " empty=", sizeof(buf));
        UtoA(g_StEmpty, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " gdi=", sizeof(buf));
        UtoA(g_StGdi, b2); p = AppendCStr(buf, p, b2, sizeof(buf));
        p = AppendCStr(buf, p, " dims=", sizeof(buf));
        UtoA(g_StDims, b3); p = AppendCStr(buf, p, b3, sizeof(buf));
        p = AppendCStr(buf, p, " lock=", sizeof(buf));
        UtoA(g_StLock, b4); p = AppendCStr(buf, p, b4, sizeof(buf));
        p = AppendCStr(buf, p, " surf=", sizeof(buf));
        UtoA(g_StSurf, b5); p = AppendCStr(buf, p, b5, sizeof(buf));
        LogLine(buf);
    }
    g_StVec = g_StEmpty = g_StGdi = g_StDims = g_StLock = g_StSurf = 0;
}

/* 每循环 prepare 裸钩 (首 5B 一条指令, 跳板拷 5B 跳回 0x4F42F5)。
 * Entry 尾跳跳板 (非 call, 栈形全程 [ret][arg], 原 ret 4)。 */

void* g_PrepareTramp = NULL;

/* 每循环 prepare 重入闸: 聊天广播块 (PvpNotice 复用的 0x55EDBF) 内部会再调一次
 * 0x4F42F0, 那不是新的一轮 prepare。让过, 否则各模块一次循环跑两遍。 */
static int g_InPrepare = 0;

/* 0x4F42F0 是"渲染前 prepare", 但**不是每帧一次**: 它有上百个静态调用点, 多处
 * 在逐对象循环里, 每帧被调 160+ 次 (见 perf 日志 prepN)。各 Poll 若跟着跑,
 * 同一轮就得跑 160 遍, 纯属重复。
 *
 * 门控 = "帧号变了 或 距上次 >= 16ms": 前者把同一帧里的重复调用压成一次, 后者
 * 保证暂停/步进时 (帧号冻结, 迷你循环里 prepare 照跑) 输入照样被采样。
 * 必须每循环跑的 (视口撑满 + 侧栏 gadget 重挂) 不入门控, 见下面分组。 */
static int      s_PrepFrame = -1;
static unsigned s_PrepMs = 0;

static int PrepDue(void)
{
    int fr = *(volatile int*)(size_t)ADDR_FRAME_NO;
    unsigned now = GetTickCount();

    if (fr != s_PrepFrame || (unsigned)(now - s_PrepMs) >= 16u)
    {
        s_PrepFrame = fr;
        s_PrepMs = now;
        return 1;
    }
    return 0;
}

/* 侧栏呈现入口 (BlitSbEntryDraw) 每帧都会补画底部电量与画中画按钮 —— 它们必须
 * 落在**侧栏面**上才跟着条带上屏。prepare 里那两次只是"侧栏不呈现"时的兜底:
 * 侧栏在呈现的那些帧, prepare 再画一遍纯属重复。
 * 判据用墙钟而不是帧号: 暂停时帧号冻结, 侧栏照样在呈现。 */
static unsigned s_BlitSbTick = 0;

static void PowerDrawBoth(void)
{
    long long tPf, tSeg;
    int due;
    /* PiP 离屏渲染期间引擎会在内部再次走到 prepare (0x4F42F0): FM_Poll 会把
     * ViewBounds 改回主视图, SB_Poll 会按主视图重建并释放 ZBuffer/大面 (PiP 正
     * 引用它们 → 野指针崩溃)。整体跳过。 */
    if (PiP_InRender()) return;
    if (g_InPrepare) return;
    g_InPrepare = 1;
    tPf = Perf_Now();

    due = PrepDue();
    if (due)
    {
    tSeg = Perf_Now(); AirWay_Poll();     Perf_Add(PF_A_AW, tSeg);
    tSeg = Perf_Now(); BuildQueue_Poll(); Perf_Add(PF_A_BQ, tSeg);
    tSeg = Perf_Now(); PatrolCircle_Poll(); Perf_Add(PF_A_PC, tSeg);
    tSeg = Perf_Now(); SmartOrder_Poll(); Perf_Add(PF_A_SO, tSeg);
    /* 兵营/重工聚集点折线 (Z 点多段, 出厂追单排空)。 */
    tSeg = Perf_Now(); RallyPath_Poll();  Perf_Add(PF_A_RP, tSeg);
    tSeg = Perf_Now(); TreeChop_Poll();   Perf_Add(PF_A_TC, tSeg);
    tSeg = Perf_Now(); FuzzyAttack_Poll(); Perf_Add(PF_A_FA, tSeg);
    tSeg = Perf_Now(); AttackMove_Poll(); Perf_Add(PF_A_AM, tSeg);
    tSeg = Perf_Now(); SmartArea_Poll();  Perf_Add(PF_A_SA, tSeg);
    tSeg = Perf_Now(); DeployPreview_Poll(); Perf_Add(PF_A_DP, tSeg);
    tSeg = Perf_Now(); MindSelect_Poll(); Perf_Add(PF_A_MS, tSeg);
    tSeg = Perf_Now(); OrderThrottle_Poll(); Perf_Add(PF_A_OT, tSeg);
    tSeg = Perf_Now(); WpCap_Poll();      Perf_Add(PF_A_WPC, tSeg);
    /* 先确定信标槽布局, 再更新放置/替换钩子和序号表的索引语义。 */
    tSeg = Perf_Now(); BeaconCap_Poll(); BeaconSP_Poll(); Perf_Add(PF_A_BC, tSeg);
    tSeg = Perf_Now(); MlCap_Poll();      Perf_Add(PF_A_MLC, tSeg);
    /* 框选候选池 500 -> 4096 (纯本地 UI 数据, 联机同样装)。 */
    tSeg = Perf_Now(); SelPool_Poll();    Perf_Add(PF_A_SELC, tSeg);
    tSeg = Perf_Now(); SWS_Poll();        Perf_Add(PF_A_SWS, tSeg);
    tSeg = Perf_Now(); RepairAll_Poll();  Perf_Add(PF_A_RA, tSeg);
    /* 侧栏放建筑时驱散地基上的自家单位 (只读+标准 Move 事件)。 */
    tSeg = Perf_Now(); PlaceScatter_Poll(); Perf_Add(PF_A_PS, tSeg);
    /* 侵略模式: 切换本地标记, 为闲置单位向范围内敌方目标发送标准事件。 */
    tSeg = Perf_Now(); Aggressive_Poll(); Perf_Add(PF_A_AG, tSeg);
    /* 多观战修复 + 观战面板排序 (联机安全, 见 Observer.cpp)。 */
    tSeg = Perf_Now(); Observer_Poll();   Perf_Add(PF_A_OB, tSeg);
    /* 光照预设: 换局后重新快照地图原值并重套当前选择。 */
    tSeg = Perf_Now(); Lighting_Poll();   Perf_Add(PF_A_LIGHT, tSeg);
    /* 战役读档后补回盟友旁建造 (一帧一个字节读, 不计时)。 */
    BuildAlly_Poll();
    }
    if (!g_InitDone) MOE_EnsureInit();
    /* 撑满视口 + 摘侧栏 gadget (隐藏原版建造栏时必须每循环都跑, 引擎每次
     * 切页/改视口都会把按钮重新挂回去)。 */
    tSeg = Perf_Now();
    FM_Poll();
    Perf_Add(PF_PREP_FM, tSeg);
    /* 原版侧栏滚动条 (拖滑块定滚动位置)。必须在 FM_Poll 之后 —— 它靠
     * FM_SidebarVisible() 判断侧栏列此刻归谁 (态1/2 那一列是地图的)。 */
    tSeg = Perf_Now();
    SS_Poll();
    Perf_Add(PF_PREP_SS, tSeg);
    /* 缩放刻度条: 探整图 / 建档位表 / 摆条 / 点选滚轮换档。必须在 FM_Poll 之后
     * —— 落位要用 FM_Poll 刚刷新出来的视口矩形。 */
    tSeg = Perf_Now();
    SB_Poll();
    Perf_Add(PF_PREP_SB, tSeg);
    /* 单机暂停/步进 + 截图按钮 + 鼠标钩重试: 都是"输入采样", 一帧采一次足够
     * (门控的后半句 16ms 保证暂停时帧号冻结也照采, 恢复不失灵)。 */
    if (due)
    {
    tSeg = Perf_Now();
    PV_Poll();
    Perf_Add(PF_B_PV, tSeg);
    /* 视口原图截图: 相机按钮悬停/点击 (只排队, 真正取图在消息帧钩里)。 */
    tSeg = Perf_Now();
    Shot_Poll();
    Perf_Add(PF_B_SHOT, tSeg);
    /* 鼠标源头折算 (缩放): 注入可能早于 WWMouse 构造, 没装上就在这里重试。
     * 放进门控里 —— 161 次/循环的空检查 + 计时要 4us/帧, 装上了就不必每遍问。 */
    tSeg = Perf_Now();
    if (!g_MouseHookDone) MOE_InstallMousePosHook();
    Perf_Add(PF_B_MHK, tSeg);
    /* 运行期后装避让钩 (结算显示 0x5C9720/0x6C8E80 / FPS 钉住 0x4F4589):
     * 这些地址可能与外部模块 Syringe 钩同址, 等对方就位后再装 (见 VecText.cpp)。 */
    tSeg = Perf_Now();
    VecText_LateInstall();
    Perf_Add(PF_B_VTS, tSeg);
    /* CCToolTip 选面/量宽用的矩形影子 = 满视图区 A (见 ScaleBar.cpp)。*/
    tSeg = Perf_Now();
    SB_PublishAView();
    Perf_Add(PF_B_PUB, tSeg);
    /* 只画侧栏面: 随条带上屏, 层级天然在鼠标之下;
     * 侧栏不呈现时 BlitSidebar 不跑, 字不会冒出来。
     * 每帧一次就够 (呈现前 BlitSbEntryDraw 里还有一次兜底), 不必跟着 prepare
     * 跑 160 遍 —— 那是本模块最大的一笔白烧。 */
    /* 兜底 (只在侧栏最近 100ms 没呈现时跑): 没接管/未呈现时侧栏面没人刷,
     * 这两样必须自己画, 否则底电与画中画按钮整帧不更新。 */
    if ((unsigned)(GetTickCount() - s_BlitSbTick) > 100u)
    {
        tSeg = Perf_Now();
        PowerDisplay_DrawSb();
        Perf_Add(PF_B_PWR, tSeg);
        tSeg = Perf_Now();
        PiP_DrawButton();
        Perf_Add(PF_B_PIPB, tSeg);
    }
    /* 阵营 UI: InitGUI/setDims 内只登记, 等本循环所有视口/侧栏消费者都跑完,
     * 在稳定点换资源; 否则会在 applyview 阶段换掉侧栏 SHP 导致绘制崩溃。 */
    tSeg = Perf_Now();
    SidebarSkin_Poll();
    Perf_Add(PF_B_SKIN, tSeg);
    /* 左下角选中信息面板: 快照选中集 + 取点击 (真正选中在下一帧做, 见 UnitPanel.cpp)。*/
    tSeg = Perf_Now();
    UP_Poll();
    Perf_Add(PF_A_UP, tSeg);
    /* 没有 AI 的对局: 每 30s 用引擎的聊天广播声明"非纯净版本"。放最后 —— 它内部
     * 会重入本函数 (被上面的闸挡掉), 不能让别的模块半截被打断。 */
    tSeg = Perf_Now();
    PvpNotice_Poll();
    Perf_Add(PF_B_PVP, tSeg);
    }
    g_InPrepare = 0;
    Perf_Add(PF_PREPARE, tPf);
}

static void* g_CallPrepare = (void*)PowerDrawBoth;
__attribute__((naked)) void MOExperience_PrepareEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "call *%0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallPrepare), "m" (g_PrepareTramp)
        : "memory", "cc");
}

/* 上屏入口钩: 每次条带呈现前先恢复底部电量 (引擎重画/上屏会盖掉)。
 * FullMap 接管时只 blit 小地图块并跳过原版整条侧栏 blit (脏标记照补)。 */

void* g_BlitSbTramp = NULL;

/* FullMap 接管时用的出口: 原版尾声等价物 + ret 4 (原 ret 4, 参数栈形一致)。
 * 只做"脏标记 + 返回", 不碰任何寄存器。 */

static void BlitSbEntryDraw(void)
{
    void* tramp;
    long long tPf = Perf_Now(), tOne;
    MOE_EnsureInit();
    MOE_SetPhase(MP_BLITSIDEBAR);
    /* 侧栏滚动条要在**呈现之前**画进侧栏面 (侧栏面靠 BlitSidebar 带上屏);
     * 排在 PowerDisplay 之后 = 层级最上, 不被底电那行字盖住。 */
    tOne = Perf_Now(); SS_Draw();               Perf_Add(PF_SB_SS, tOne);
    s_BlitSbTick = GetTickCount();   /* 上面那两样已由本次呈现代画, prepare 兜底可跳过 */
    tOne = Perf_Now(); PowerDisplay_DrawSb();   Perf_Add(PF_SB_PWR, tOne);
    tOne = Perf_Now(); PiP_DrawButton();        Perf_Add(PF_SB_PIP, tOne);
    tOne = Perf_Now();
    tramp = (void*)(size_t)FM_BlitSb();   /* 0 = 不接管, 返回引擎跳板 */
    Perf_Add(PF_SB_FM, tOne);
    Perf_Add(PF_BLITSB, tPf);
    if (tramp) g_BlitSbTramp = tramp;
}

static void* g_CallBlitSb = (void*)BlitSbEntryDraw;
__attribute__((naked)) void MOExperience_BlitSbEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "call *%0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallBlitSb), "m" (g_BlitSbTramp)
        : "memory", "cc");
}

/* 呈现入口钩 (空操作占位, 只保栈形平衡)。 */
void* g_UpdateTramp = NULL;

static void DrawPresentArg(void* surf)
{
    (void)surf;
}
static void* g_CallUpdate = (void*)DrawPresentArg;
__attribute__((naked)) void MOExperience_UpdateEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "push %%edx\n\t"
        "call *%0\n\t"
        "add $4, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallUpdate), "m" (g_UpdateTramp)
        : "memory", "cc");
}

/* ---------------- 缩小档: 渲染期把 Composite/地图面换成大离屏面 ----------------
 * GScreenClass::Render (0x4F4480) 入口把 [0x88731C]/[0x8872FC] 换成 R 大面
 * (两槽尺寸必须一致), 渲染完还原并降采样。首 8B 两条完整指令, 跳回 0x4F4488。 */
void* g_RenderTramp = NULL;

static void RenderEntrySwap(void)
{
    long long tPf = Perf_Now();
    /* PiP 离屏渲染期间引擎可能再走一次主渲染入口; 此时主视图换面/截胡一律跳过。*/
    if (PiP_InRender()) { Perf_Add(PF_RENDERIN, tPf); return; }
    /* 聚焦时小地图跳转"截胡": 必须在主视图渲染之前退回主相机 (见 PiP)。*/
    PiP_PreRender();
    /* 必须在引擎动 R 之前 (SwapIn 那一步会把 [0x88731C] 换成大面)。*/
    SB_ViewPreRender();
    SB_RenderSwapIn();
    Perf_Add(PF_RENDERIN, tPf);
}
static void* g_CallRender = (void*)RenderEntrySwap;
__attribute__((naked)) void MOExperience_RenderEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "call *%0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallRender), "m" (g_RenderTramp)
        : "memory", "cc");
}

/* 缩小档: 大面暴露窗口压到只剩三趟地图 (0x4F4492 让出, 0x4F44CB 装回)。
 * 函数体中间的钩, 壳里不改寄存器。 */
void* g_PreCurTramp = NULL;
void* g_MapTramp = NULL;
/* SB_RenderSuspend 置 1 时把 eax 换成 g_PreCurSurf (光标那几笔直接吃 eax, 不看全局)。*/
int   g_PreCurWin = 0;
void* g_PreCurSurf = NULL;

/* 0x4F4492 在函数体中间: 换 eax 只能改 pushal 帧的 EAX 槽 [esp+0x1C]。 */
__attribute__((naked)) void MOExperience_PreCurEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "cmpl $0, %0\n\t"             /* SB_RenderSuspend 让出了没有 */
        "je 2f\n\t"
        "movl %1, %%ecx\n\t"
        "movl %%ecx, 28(%%esp)\n\t"   /* 改 pushal 帧的 EAX 槽 → popal 还原回去 */
        "2:\n\t"
        "popal\n\t"
        "jmp *%2\n\t"
        :
        : "m" (g_PreCurWin), "m" (g_PreCurSurf), "m" (g_PreCurTramp)
        : "memory", "cc");
}

static void MapC(void)
{
    SB_RenderResume();
}
static void* g_CallMap = (void*)MapC;
__attribute__((naked)) void MOExperience_MapEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "call *%0\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallMap), "m" (g_MapTramp)
        : "memory", "cc");
}

/* chrome pass (底栏/侧栏按窗口坐标画): 0x4F44FD 让出, 0x4F4505 装回。 */
void* g_ChromePreTramp = NULL;
void* g_ChromePostTramp = NULL;

static void ChromePreC(void)
{
    SB_RenderSuspend(0);
}
static void* g_CallChromePre = (void*)ChromePreC;
__attribute__((naked)) void MOExperience_ChromePreEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "call *%0\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallChromePre), "m" (g_ChromePreTramp)
        : "memory", "cc");
}

static void ChromePostC(void)
{
    SB_RenderResume();
}
static void* g_CallChromePost = (void*)ChromePostC;
__attribute__((naked)) void MOExperience_ChromePostEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "call *%0\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallChromePost), "m" (g_ChromePostTramp)
        : "memory", "cc");
}

/* 三趟地图画完、引擎 UI 之前还原窗口面 + 降采样 (首 5B, 跳回 0x4F4520)。 */
void* g_AfterMapTramp = NULL;

static void AfterMapC(void)
{
    long long tPf = Perf_Now();
    long long tWth;
    MOE_EnsureInit();
    /* 顺序必须是 还原 -> 天气 -> 呈现: 缩小档的本帧原图在刚换下来的大面上,
     * 天气画进大面后降采样才会带着它进窗口面; 无UI截图与存档缩略图取的也是
     * 这张原图, 天气因此一起被截到。1x/放大档原图在窗口 Composite, 同样成立。 */
    SB_RenderSwapOut();
    tWth = Perf_Now();
    Weather_Draw();
    Perf_Add(PF_D_WTH, tWth);
    SB_AfterMapPresent();
    PiP_AfterMap();
    Perf_Add(PF_AFTERMAP, tPf);
}
static void* g_CallAfterMap = (void*)AfterMapC;
__attribute__((naked)) void MOExperience_AfterMapEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "call *%0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallAfterMap), "m" (g_AfterMapTramp)
        : "memory", "cc");
}


/* 边缘卷屏死区按屏幕空间算: 入口把点换回物理鼠标 (首 7B, 跳回 0x692B67)。 */
void* g_EdgeFixTramp = NULL;

static void EdgeFixC(Point2D* pt)
{
    MOE_EnsureInit();
    SB_EdgeScrollPointFix(pt);
}
static void* g_CallEdgeFix = (void*)EdgeFixC;
__attribute__((naked)) void MOExperience_EdgeFixEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "movl 36(%%esp), %%eax\n\t"
        "pushl %%eax\n\t"
        "call *%0\n\t"
        "addl $4, %%esp\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallEdgeFix), "m" (g_EdgeFixTramp)
        : "memory", "cc");
}

/* ProcessClickCoords (所有地图点击的总闸, 只判 X<0/Y<0、无上界): 缩小档下
 * 视口外的点入口明确拒掉 (映射值 SB_PtInView + 物理坐标 SB_PtInRawView,
 * 任一出界即拒), 否则底栏点击变地图下令。只 SB_Out 动手。
 * 拒掉时自己 ret 0x18。首 7B, 跳板跳回 0x692307。
 *
 * ⚠️ 例外: 侧栏顶部那一块走小地图点击门 (0x692406), 判据只能是**物理**鼠标
 * 位置 (映射值已钳进 R, 看不出界; 见 FM_ShouldDeferClick)。 */
void* g_ClickCoordsTramp = NULL;
static int g_ClickResult = 0;

/* 返回值: -1 = 走原版; 0 = 拒掉 (返回 false); 1 = 已在 C 里跑完原函数,
 * 结果放在 g_ClickResult (naked 入口用它做返回值)。 */
static int ClickCoordsReject(void* regs)
{
    static int s_tick = 0;
    int* r = (int*)regs;
    Point2D* pt;
    int gx = 0, gy = 0, mode = 0;
    pt = (Point2D*)(size_t)r[9];      /* pushal 帧: [8]=返回地址, [9]=arg1 */
    if (!IsPlausiblePtr(pt)) return -1;
    /* 小窗渲染期间若游戏内部又走了这个入口, 一律按原版跑, 别重入换表/换相机。 */
    if (PiP_InRender()) return -1;

    /* 小窗: 操作模式把点击重映射到小窗里的世界位置; 其余情况按老规矩吞/放行。 */
    if (GtMouseGameXY(&gx, &gy)) mode = PiP_ClickCoordsMode(gx, gy);
    if (mode == 1) return 0;
    if (mode == 2)
    {
        int px = 0, py = 0, ox, oy, ok;
        if (!PiP_BeginClickMap(gx, gy, &px, &py)) return 0;
        ox = pt->X; oy = pt->Y;
        pt->X = px; pt->Y = py;
        ok = ((Fn_ClickCoords)g_ClickCoordsTramp)((void*)(size_t)r[6], pt,
                 (CellStruct*)(size_t)r[10], (CoordStruct*)(size_t)r[11],
                 (void**)(size_t)r[12], (unsigned char*)(size_t)r[13],
                 (unsigned char*)(size_t)r[14]);
        pt->X = ox; pt->Y = oy;
        PiP_EndClickMap();
        g_ClickResult = ok ? 1 : 0;
        return 1;
    }

    if (SB_PtInView(((const int*)pt)[0], ((const int*)pt)[1])) return -1;
    /* 侧栏顶部那一块交给后面的点击门吞, 别在这里拒掉 (放行而没人接手 = 点成对
     * 地图某点的下令, 比点不动更糟, 所以判据里含"门武装好了没有")。*/
    if (SB_Zoomed() && FM_ShouldDeferClick()) return -1;
    /* 映射值已全钳制 (框选不断崖), 出界只能看物理: 栏带点击物理必在 A 外。
     * Gt 失败则沿用旧路 (映射判), 不多事。 */
    if (SB_Zoomed())
    {
        int rx = 0, ry = 0;
        if (GtMouseGameXY(&rx, &ry) && !SB_PtInRawView(rx, ry)) return 0;
    }
    /* 真拒掉才打一条 (2 秒一条): 确认底栏点击走到了这条总闸。 */
    if (--s_tick <= 0)
    {
        char b1[16], b2[16], buf[128];
        unsigned q = 0;
        unsigned now = GetTickCount();
        s_tick = 120;
        q = AppendCStr(buf, q, "sbar: click outside view ", sizeof(buf));
        UtoA((unsigned)((const int*)pt)[0], b1); q = AppendCStr(buf, q, b1, sizeof(buf));
        q = AppendCh(buf, q, ',', sizeof(buf));
        UtoA((unsigned)((const int*)pt)[1], b2); q = AppendCStr(buf, q, b2, sizeof(buf));
        q = AppendCStr(buf, q, " tick=", sizeof(buf));
        UtoA(now, b1); q = AppendCStr(buf, q, b1, sizeof(buf));
        LogLine(buf);
    }
    return 0;
}
static void* g_CallClickCoords = (void*)ClickCoordsReject;
__attribute__((naked)) void MOExperience_ClickCoordsEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushl %%esp\n\t"                 /* regs (pushal 帧) */
        "call *%0\n\t"
        "addl $4, %%esp\n\t"
        "cmpl $-1, %%eax\n\t"
        "je 1f\n\t"                       /* -1: 走原版 */
        "testl %%eax, %%eax\n\t"
        "jz 2f\n\t"                       /* 0: 拒掉 */
        "popal\n\t"                       /* 1: C 已跑完原函数 */
        "movl %2, %%eax\n\t"
        "ret $0x18\n\t"
        "2:\n\t"
        "popal\n\t"
        "xorl %%eax, %%eax\n\t"
        "ret $0x18\n\t"
        "1:\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallClickCoords), "m" (g_ClickCoordsTramp), "m" (g_ClickResult)
        : "memory", "cc");
}

/* Clamp_Center 接管: 视口比地图大时钉正中。整条替换原版、不回调,
 * 只在缩放启用时装钩 (见 VecText.cpp)。 */
static int SbClampCenter(void* self, Point2D* c)
{
    (void)self;
    if (!IsPlausiblePtr(c)) return 0;
    return SB_ClampFix(c);
}
static void* g_CallClamp = (void*)SbClampCenter;

__attribute__((naked)) void MOExperience_ClampCenterEntry(void)
{
    __asm__ volatile (
        "movl 4(%%esp), %%eax\n\t"        /* arg1 = Point2D* (原版只收这一个栈参) */
        "pushl %%ecx\n\t"
        "pushl %%eax\n\t"                  /* C 的第2实参 self (原版不用 ecx) */
        "pushl %%eax\n\t"                  /* C 的第1实参 c */
        "call *%0\n\t"
        "addl $8, %%esp\n\t"
        "popl %%ecx\n\t"
        "ret $4\n\t"                     /* 与原版 epilogue 一致 */
        :
        : "m" (g_CallClamp)
        : "memory", "cc");
}

/* 小地图/程序化相机定位 (0x6D6070) 入口钩: 只标记, 不动栈/寄存器。 */
void* g_CameraSetTramp = NULL;
static void CameraSetC(void* regs)
{
    int* r = (int*)regs;   /* pushal 后: [8]=返回地址, [9]=arg1 (CoordStruct* 世界坐标) */
    PiP_OnCameraSet((const int*)(size_t)r[9]);
}
static void* g_CallCameraSet = (void*)CameraSetC;
__attribute__((naked)) void MOExperience_CameraSetEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushl %%esp\n\t"
        "call *%0\n\t"
        "addl $4, %%esp\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallCameraSet), "m" (g_CameraSetTramp)
        : "memory", "cc");
}

/* RadarClass::Action 内部钳制前 (0x653D92) 入口钩: 读 si/di = 引擎算出的未钳制格,
 * 交 PiP 留存 (小窗按自己尺寸重钳, 才能贴到地图边缘)。**只读**, 不动状态。 */
void* g_RadarCellTramp = NULL;
static void RadarCellC(void* regs)
{
    int* r = (int*)regs;   /* pushal 后: [0]=edi, [1]=esi */
    PiP_OnRadarRawCell((int)(short)(r[1] & 0xFFFF),
                       (int)(short)(r[0] & 0xFFFF));
}
static void* g_CallRadarCell = (void*)RadarCellC;
__attribute__((naked)) void MOExperience_RadarClampEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushl %%esp\n\t"           /* arg = 保存寄存器区指针 (edi 在 [esp]) */
        "call *%0\n\t"
        "addl $4, %%esp\n\t"
        "popal\n\t"
        "jmp *%1\n\t"               /* 跳板 = 原 6B + jmp 0x653D98 */
        :
        : "m" (g_CallRadarCell), "m" (g_RadarCellTramp)
        : "memory", "cc");
}

/* Follow 命令 (0x537A10) 入口钩: 小窗聚焦时 F 改成"小窗跟随", 主窗口不动。
 * 原函数收尾是 ret 4 (0x537A39 = c2 04 00), 吞掉时同样 ret 4。
 * popal 不改 EFLAGS, 所以 test/popal/jnz 的顺序是安全的。 */
void* g_FollowTramp = NULL;
static int FollowC(void)
{
    return PiP_FollowCommand();
}
static void* g_CallFollow = (void*)FollowC;
__attribute__((naked)) void MOExperience_FollowEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "call *%0\n\t"
        "testl %%eax, %%eax\n\t"
        "popal\n\t"
        "jnz 1f\n\t"
        "jmp *%1\n\t"                     /* 0 = 放行原版 (主窗口跟随) */
        "1:\n\t"
        "ret $4\n\t"                      /* 1 = 小窗接管, 按原函数收尾返回 */
        :
        : "m" (g_CallFollow), "m" (g_FollowTramp)
        : "memory", "cc");
}


/* 迷雾 DrawPixelEffects 入口钩: ViewBounds=R 而面是窗口面即越界, 先换大面挡。
 * 挂函数入口 (跳回 0x6D7845), 不挂 E8 调用点。引擎自己还原。 */
void* g_ShroudTramp = NULL;

static void ShroudC(void)
{
    long long tPf = Perf_Now();
    SB_ShroudGuard();
    Perf_Add(PF_SHROUD, tPf);
}
static void* g_CallShroud = (void*)ShroudC;

__attribute__((naked)) void MOExperience_ShroudEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "call *%0\n\t"
        "popal\n\t"
        "jmp *%1\n\t"                     /* 跳板 = 原 5B + jmp 0x6D7845 */
        :
        : "m" (g_CallShroud), "m" (g_ShroudTramp)
        : "memory", "cc");
}

/* 通用拉伸 blit (0x6BA580) 守卫: 面/矩形非法或矩形两张面都不沾即跳过 (防崩)。
 * 只 SB_Zoomed 检查, 1x 原样跑跳板。跳过时同样 ret 0x10。 */
void* g_BlitGuardTramp = NULL;

static int BlitGuardC(void* r, void* s1, void* s2)
{
    void** vt;
    int* ri;
    int i;
    /* PiP 第二摄像机离屏渲染中: 几何自洽, 原样放行, 不套主视图缩放档的判定。 */
    if (PiP_InRender()) return 1;
    if (!SB_Zoomed()) return 1;
    /* 面指针野了直接跳过。*/
    if (!IsPlausiblePtr(s1) || !IsPlausiblePtr(s2))
    {
        static int l = 0;
        if (!l) { l = 1; LogLine("blit: skip wild surf"); }
        return 0;
    }
    vt = *(void***)s1;
    if (!vt || !IsPlausiblePtr(vt))
    {
        static int l = 0;
        if (!l) { l = 1; LogLine("blit: skip wild surf vt"); }
        return 0;
    }
    vt = *(void***)s2;
    if (!vt || !IsPlausiblePtr(vt))
    {
        static int l = 0;
        if (!l) { l = 1; LogLine("blit: skip wild surf vt2"); }
        return 0;
    }
    /* 矩形先验 (纯算术): 野矩形不必再付虚表调用。 */
    if (!IsPlausiblePtr(r))
    {
        static int l = 0;
        if (!l) { l = 1; LogLine("blit: skip wild rect ptr"); }
        return 0;
    }
    ri = (int*)r;
    for (i = 0; i < 4; i++)
    {
        int v = ri[i];
        if (v < -32768 || v > 32767)
        {
            static int l = 0;
            if (!l)
            {
                char b1[16], buf[128];
                unsigned q = 0;
                l = 1;
                q = AppendCStr(buf, q, "blit: skip wild rect v=", sizeof(buf));
                UtoA((unsigned)(v < 0 ? -v : v), b1);
                q = AppendCStr(buf, q, b1, sizeof(buf));
                LogLine(buf);
            }
            return 0;
        }
    }
    /* 尺寸/pitch 离谱也跳过 (16bpp pitch = width*2 对齐, 野了行指针飞)。 */
    {
        int w1 = GtSurfGet(s1, GtVT_GET_WIDTH), h1 = GtSurfGet(s1, GtVT_GET_HEIGHT);
        int w2 = GtSurfGet(s2, GtVT_GET_WIDTH), h2 = GtSurfGet(s2, GtVT_GET_HEIGHT);
        int p1 = GtSurfGet(s1, GtVT_GET_PITCH), p2 = GtSurfGet(s2, GtVT_GET_PITCH);
        if (w1 < 1 || w1 > 8192 || h1 < 1 || h1 > 8192
            || w2 < 1 || w2 > 8192 || h2 < 1 || h2 > 8192
            || p1 < w1 * 2 || p1 > w1 * 2 + 1024
            || p2 < w2 * 2 || p2 > w2 * 2 + 1024)
        {
            static int l = 0;
            if (!l) { l = 1; LogLine("blit: skip insane surf dims/pitch"); }
            return 0;
        }
        /* ---------------- 0x6BA580 的矩形坐标系 (判据必须照它写) ----------------
         * `BlitImage(rect, src)` 一个矩形给两张面共用, 但两边用法完全不同:
         *   源: `Lock(0,0)` (0x6BA5B8) 之后线性走, 每行 `src += 2*w` (0x6BA637)
         *       ⇒ 源的 x/y 根本没用, 只要 w<=w2 且 h<=h2 就安全。
         *   目标: `Lock(0,0) + (x+y)*2` (0x6BA628), 行步进 = 目标 pitch
         *       (0x6BA653) ⇒ 目标必须 x,y,w,h 整个落在 s1 内 (§25 那起 0x6BA643)。
         * 两边各按各的判; 目标不合就把 x/y 夹进 s1 照画; 两张都沾不上才跳过。 */
        {
            int okSrc = (ri[2] > 0 && ri[3] > 0 && ri[2] <= w2 && ri[3] <= h2);
            int okDst = (ri[0] >= 0 && ri[1] >= 0 && ri[2] > 0 && ri[3] > 0
                         && ri[0] <= w1 - ri[2] && ri[1] <= h1 - ri[3]);
            if (!okSrc && !okDst)
            {
                static int l = 0;
                if (!l)
                {
                    char b1[16], buf[160];
                    unsigned q = 0;
                    l = 1;
                    q = AppendCStr(buf, q, "blit: skip unclipped s1=", sizeof(buf));
                    UtoA((unsigned)w1, b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCh(buf, q, 'x', sizeof(buf));
                    UtoA((unsigned)h1, b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCStr(buf, q, " s2=", sizeof(buf));
                    UtoA((unsigned)w2, b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCh(buf, q, 'x', sizeof(buf));
                    UtoA((unsigned)h2, b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCStr(buf, q, " rect=", sizeof(buf));
                    UtoA((unsigned)ri[0], b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCh(buf, q, ',', sizeof(buf));
                    UtoA((unsigned)ri[1], b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCh(buf, q, ',', sizeof(buf));
                    UtoA((unsigned)ri[2], b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    q = AppendCh(buf, q, ',', sizeof(buf));
                    UtoA((unsigned)ri[3], b1);
                    q = AppendCStr(buf, q, b1, sizeof(buf));
                    LogLine(buf);
                }
                return 0;
            }
        /* 源容得下但 x/y 出目标面 (侧栏图标那类): 把 x/y 夹进 s1 再照画。宁可位置略有
         * 偏差, 也别整块不画, 而且绝不越界。 */
        if (!okDst && okSrc)
        {
            if (ri[2] > w1) ri[2] = w1;
            if (ri[3] > h1) ri[3] = h1;
            if (ri[2] <= 0 || ri[3] <= 0) return 0;
            if (ri[0] < 0) ri[0] = 0;
            if (ri[1] < 0) ri[1] = 0;
            if (ri[0] > w1 - ri[2]) ri[0] = w1 - ri[2];
            if (ri[1] > h1 - ri[3]) ri[1] = h1 - ri[3];
        }
        }
    }
    return 1;
}
static void* g_CallBlitGuard = (void*)BlitGuardC;
__attribute__((naked)) void MOExperience_BlitGuardEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "movl 36(%%esp), %%eax\n\t"
        "movl 40(%%esp), %%ecx\n\t"
        "movl 44(%%esp), %%edx\n\t"
        "pushl %%edx\n\t"
        "pushl %%ecx\n\t"
        "pushl %%eax\n\t"
        "call *%0\n\t"
        "addl $12, %%esp\n\t"
        "testl %%eax, %%eax\n\t"
        "popal\n\t"
        "jnz 1f\n\t"
        "xorl %%eax, %%eax\n\t"
        "ret $0x10\n\t"
        "1:\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallBlitGuard), "m" (g_BlitGuardTramp)
        : "memory", "cc");
}


/* 放大前那次提示框绘制跳过: 放大档只跑 Process 不画, 否则重影。
 * 须自己跑 Process (刷 Dimension/计时), 只跳绘制。 */
#define ADDR_TIPMANAGER      0x00887368u  /* CCToolTip::Instance */
#define ADDR_TIP_PRO_NEXT    0x006A7090u  /* mov dl,[0xB0B518] —— 跳过点 */
#define ADDR_TIP_PROCESS     0x00724AD0u  /* ToolTipManager::Process (thiscall, 无参) */

void* g_TipPreDrawTramp = NULL;
static void* g_TipPreDrawDest = NULL;

/* bool Process() { JMP_THIS(0x724AD0); } —— 无参无栈清理 (0x724B7C 裸 ret)。 */
typedef void (__fastcall *TipProcessFn)(void* self);

static void* TipPreDrawSkip(void)
{
    void* self;
    static int s_logged = 0;
    MOE_EnsureInit();
    g_TipPreDrawDest = SB_In()
                       ? (void*)(size_t)ADDR_TIP_PRO_NEXT : g_TipPreDrawTramp;
    if (!g_TipPreDrawDest) g_TipPreDrawDest = (void*)(size_t)ADDR_TIP_PRO_NEXT;
    if (g_TipPreDrawDest == g_TipPreDrawTramp) return g_TipPreDrawTramp;
    MOE_SetPhase(MP_TIPPRE);
    self = *(void**)(size_t)ADDR_TIPMANAGER;
    if (self && IsPlausiblePtr(self))
        ((TipProcessFn)(size_t)ADDR_TIP_PROCESS)(self);
    if (!s_logged)
    {
        s_logged = 1;
        LogLine("tip: pre-magnify draw skipped");
    }
    return g_TipPreDrawDest;
}

static void* g_CallTipPre = (void*)TipPreDrawSkip;
__attribute__((naked)) void MOExperience_TipPreDrawEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "call *%0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallTipPre), "m" (g_TipPreDrawDest)
        : "memory", "cc");
}

/* 引擎看到的鼠标位置 (源头折算): 折虚表 +0x34 (11 个消费点一次覆盖),
 * gadget/光标/雷达走别的槽不受影响。1x 恒等。 */
#define WWMOUSE_VT_GETPOS   0x34u
#define WWMOUSE_OFF_X       0x1C
#define WWMOUSE_OFF_Y       0x20

static Point2D s_MouseVp;
static void*   g_MousePosRet = 0;    /* 裸壳 popal 之后要把返回值塞回 EAX */
static void*   g_MouseVtSlot = 0;
static void*   g_MouseVtOld  = 0;

static void MOE_MousePos(void* out)
{
    void* m = *(void**)ADDR_WWMOUSE;
    int mx = 0, my = 0;
    if (!IsPlausiblePtr(m))
    {
        g_MousePosRet = (Point2D*)out;
        return;
    }
    mx = *(int*)((char*)m + WWMOUSE_OFF_X);
    my = *(int*)((char*)m + WWMOUSE_OFF_Y);
    s_MouseVp.X = mx;
    s_MouseVp.Y = my;
    if (SB_Zoomed()) SB_MapPoint(&s_MouseVp);
    /* 出参没人读也顺手填上 (调用者栈上临时量, 同口径防脏值)。 */
    if (out && IsPlausiblePtr(out))
    {
        ((Point2D*)out)->X = s_MouseVp.X;
        ((Point2D*)out)->Y = s_MouseVp.Y;
        g_MousePosRet = (Point2D*)out;
    }
    else g_MousePosRet = &s_MouseVp;
}

/* 虚表槽 __thiscall, 1 栈参 ⇒ ret 4。入点 [esp+4]=出参, pushal 后在 [esp+36]。 */
static void* g_CallMousePos = (void*)MOE_MousePos;
__attribute__((naked)) void MOE_MousePosEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "movl 36(%%esp), %%eax\n\t"   /* 出参 */
        "pushl %%eax\n\t"
        "call *%0\n\t"
        "addl $4, %%esp\n\t"
        "popal\n\t"
        "movl %1, %%eax\n\t"          /* popal 把 EAX 还原了, 重新塞返回值 */
        "ret $4\n\t"
        :
        : "m" (g_CallMousePos), "m" (g_MousePosRet)
        : "memory", "cc");
}

void MOE_InstallMousePosHook(void)
{
    void* m = *(void**)ADDR_WWMOUSE;
    void** vt;
    unsigned char* slot;
    DWORD old = 0;
    char b1[16], buf[128];
    unsigned p = 0;
    if (g_MouseHookDone) return;
    if (!IsPlausiblePtr(m))
    {
        /* 注入早于 WWMouse 构造: 下循环重试 (日志只打一次)。 */
        static int s_waited = 0;
        if (!s_waited)
        {
            s_waited = 1;
            LogLine("moe: mouse hook wait (no WWMouse::Instance)");
        }
        return;
    }
    vt = *(void***)(void*)m;   /* 虚表地址 = 实例首 dword */
    if (!vt || !IsPlausiblePtr(vt))
    {
        LogLine("moe: mouse hook OFF (no vtable)");
        return;
    }
    g_MouseVtSlot = (void*)(vt + WWMOUSE_VT_GETPOS / sizeof(void*));
    if (!IsPlausiblePtr(g_MouseVtSlot))
    {
        LogLine("moe: mouse hook OFF (slot implausible)");
        g_MouseVtSlot = 0;
        return;
    }
    g_MouseVtOld = *(void**)g_MouseVtSlot;
    if (g_MouseVtOld == (void*)MOE_MousePosEntry)
    {
        g_MouseHookDone = 1;
        LogLine("moe: mouse hook already ON");
        return;
    }
    slot = (unsigned char*)g_MouseVtSlot;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old))
    {
        LogLine("moe: mouse hook OFF (VirtualProtect)");
        return;
    }
    *(void**)slot = (void*)MOE_MousePosEntry;
    VirtualProtect(slot, sizeof(void*), old, &old);
    g_MouseHookDone = 1;
    p = AppendCStr(buf, p, "moe: mouse hook ON vt=", sizeof(buf));
    UtoA((unsigned)(size_t)g_MouseVtSlot, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
    p = AppendCStr(buf, p, " old=", sizeof(buf));
    UtoA((unsigned)(size_t)g_MouseVtOld, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
    LogLine(buf);
}

/* 0 = 还没装上 (prepare 每循环重试; 见 PowerDrawBoth)。 */
int MOE_MousePosPending(void) { return g_MouseHookDone ? 0 : 1; }

/* 鼠标按钮消息路 (0x6930A0): 点击点从 Win32 lParam 取, 不过 WWMouse。
 * 只换第 4 实参那个指针为折算副本 (槽在 0x6930A0 自己栈帧上, ret 弹掉不影响
 * 窗口过程); 副本须是打包好的 lParam ((y<<16)|x), 不能放 Point2D。
 * 不折则"按下点"(物理)与"当前点"(视口)差 A/R 倍 ⇒ 单击判拖框。
 * call 前后手动 push/pop ecx (入口 ecx=this, 跳板拿它当 DisplayClass)。
 * 栈逐字节平衡 (尾跳跳板, 原 ret 0x10)。 */

void* g_WndMouseTramp = NULL;

/* 替引擎读的那份 lParam。0x6930A0 全程单线程、不泵消息, 一份就够。 */
static unsigned s_WndLp;                 /* 低 16 位 x / 高 16 位 y, 与 lParam 同编码 */
static unsigned* const s_WndLpP = &s_WndLp;   /* 裸钩操作数只许 "m", 传指针 */

/* 把 lParam 里的 (x,y) 折成视口点, 按 lParam 的编码塞回 s_WndLp。折算与
 * WWMouseClass 虚表 +0x34 那条**同一个式子** (SB_MapPoint), 这样"按下时的点"
 * 与"每帧读到的点"才同一坐标系 —— 框选状态机 (0x4AC380) 正是拿这两个比。 */
static void MOE_WndFixLParam(unsigned slot)
{
    unsigned lp, out;
    Point2D pt;
    int x, y;
    if (!slot) return;
    lp = *(unsigned*)(size_t)slot;
    x = (int)(short)(lp & 0xFFFFu);
    y = (int)(short)((lp >> 16) & 0xFFFFu);
    if (SB_Zoomed())
    {
        pt.X = x;
        pt.Y = y;
        SB_MapPoint(&pt);
        x = pt.X;
        y = pt.Y;
    }
    /* lParam 按 (y<<16)|x 打包, masking 收尾 (值域早被映射钳住, 不会 wrap)。 */
    out = ((unsigned)(y & 0xFFFF) << 16) | (unsigned)(x & 0xFFFF);
    s_WndLp = out;
}

static void* g_CallWndFix = (void*)MOE_WndFixLParam;

__attribute__((naked)) void MOExperience_WndMouseEntry(void)
{
    /* 裸钩铁律见文件头: 操作数只许 "m"; call 前后手动保 ecx (入口 this);
     * 栈逐字节平衡 (尾跳跳板)。 */
    __asm__ volatile (
        "movl 0x10(%%esp), %%eax\n\t"    /* 第4实参 = &lParam */
        "pushl %%ecx\n\t"                /* 保住 this */
        "pushl %%eax\n\t"
        "call *%0\n\t"                   /* 折算进 s_WndLp (cdecl, 1 个实参) */
        "addl $4, %%esp\n\t"
        "popl %%ecx\n\t"                 /* 还原 this */
        "movl %1, %%eax\n\t"             /* eax = &s_WndLp */
        "movl %%eax, 0x10(%%esp)\n\t"    /* 第4实参换成我们的副本 */
        "jmp *%2\n\t"                    /* 尾跳跳板 → 0x6930A8 */
        :
        : "m" (g_CallWndFix), "m" (s_WndLpP), "m" (g_WndMouseTramp)
        : "memory", "cc");
}

/* InitGUI 入口钩: 先纠 SidebarBounds.X (视口铺满后一次性布局全错 168)。 */
void* g_InitGuiTramp = NULL;

static void InitGuiEntryNote(void)
{
    FM_SyncSidebarColumn();
}
static void* g_CallInitGui = (void*)InitGuiEntryNote;

__attribute__((naked)) void MOExperience_InitGuiEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "call *%0\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallInitGui), "m" (g_InitGuiTramp)
        : "memory", "cc");
}

/* gadget 输入钩: 先把横跨视口的容器宽度收成"视口减侧栏列" (FM_NoteGadgetInput)。 */

void* g_GadgetInputTramp = NULL;

static void GadgetInputEntryNote(void* self)
{
    FM_NoteGadgetInput(self);
}
static void* g_CallGadgetInput = (void*)GadgetInputEntryNote;

__attribute__((naked)) void MOExperience_GadgetInputEntry(void)
{
    __asm__ volatile (
        "pushal\n\t"
        "pushfl\n\t"
        "push %%ecx\n\t"
        "call *%0\n\t"
        "add $4, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "jmp *%1\n\t"
        :
        : "m" (g_CallGadgetInput), "m" (g_GadgetInputTramp)
        : "memory", "cc");
}

/* UI 层链路 (放大呈现之后跑, 各层仍 1:1。顺序见函数内, 后者压前者)。 */
int MOE_DrawUILayers(void* surf, int surfW, int surfH, int surfPitch,
                     int* bitLineH, int* screenW, int* pMsgDrew)
{
    int drew = 0, rc, lh, sw;
    RectangleStruct viewA;
    static int s_IconPreload = 0;
    MOE_SetPhase(MP_UILAYER);
    if (pMsgDrew) *pMsgDrew = 0;
    if (!IsPlausiblePtr(surf)) return 0;
    if (surfW <= 0 || surfH <= 0 || surfPitch <= 0) return 0;
    if (!s_IconPreload)
    {
        s_IconPreload = 1;
        Icon_Preload();
    }
    lh = GtBitLineHeight();
    /* 布局基准取视图区 A (1752), 不是视口 R (放大档 R 才几百, 居中全偏左)。 */
    FM_GetViewRects(&viewA, 0);
    sw = (viewA.Width > 200) ? viewA.Width : GtScreenW();
    if (bitLineH) *bitLineH = lh;
    if (screenW) *screenW = sw;
    /* inband 门判据先给: MsgText 提前 return 会跳过, 原版名单就盖不住。 */
    g_SWCompW = surfW; g_SWCompH = surfH;
    g_MapRight = FM_MapRightEdge();
    {
        long long tSeg = Perf_Now();
        rc = MsgText_DrawFrame(surf, lh, sw, surfW, surfH, surfPitch);
        Perf_Add(PF_MSG_TEXT, tSeg);
    }
    if (rc < 0) return drew;
    if (rc == 1) { drew = 1; if (pMsgDrew) *pMsgDrew = 1; }
    {
        long long tSeg = Perf_Now();
        rc = SWPanel_Draw(surf, lh, surfW, surfH, surfPitch);
        Perf_Add(PF_MSG_SWP, tSeg);
    }
    if (rc < 0) return drew;
    if (rc == 1) drew = 1;
    {
    long long tSeg = Perf_Now(), tOne;
    tOne = Perf_Now(); SWS_Draw(surf, surfW, surfH, surfPitch);            Perf_Add(PF_D_SWS, tOne);
    tOne = Perf_Now(); SmartOrder_Draw(surf, surfW, surfH, surfPitch);     Perf_Add(PF_D_SO, tOne);
    tOne = Perf_Now(); PatrolCircle_Draw(surf, surfW, surfH, surfPitch);   Perf_Add(PF_D_PC, tOne);
    tOne = Perf_Now(); RallyPath_Draw(surf, surfW, surfH, surfPitch);      Perf_Add(PF_D_RP, tOne);
    tOne = Perf_Now(); FuzzyAttack_Draw(surf, surfW, surfH, surfPitch);    Perf_Add(PF_D_FA, tOne);
    tOne = Perf_Now(); SmartArea_Draw(surf, surfW, surfH, surfPitch);      Perf_Add(PF_D_SA, tOne);
    tOne = Perf_Now(); TreeChop_Draw(surf, surfW, surfH, surfPitch);       Perf_Add(PF_D_TC, tOne);
    tOne = Perf_Now(); DeployPreview_Draw(surf, surfW, surfH, surfPitch);  Perf_Add(PF_D_DP, tOne);
    tOne = Perf_Now(); WeaponRange_Draw(surf, surfW, surfH, surfPitch);    Perf_Add(PF_D_WR, tOne);
    tOne = Perf_Now(); Aggressive_Draw(surf, surfW, surfH, surfPitch);     Perf_Add(PF_D_AG, tOne);
    tOne = Perf_Now(); Fav_DrawArrows(surf, surfW, surfH, surfPitch);      Perf_Add(PF_D_FAV, tOne);
    tOne = Perf_Now(); Fav_DrawBeaconArrows(surf, surfW, surfH, surfPitch); Perf_Add(PF_D_FAV, tOne);
    tOne = Perf_Now(); if (FM_DrawRadarTo(surf)) drew = 1;                 Perf_Add(PF_D_RADAR, tOne);
    Perf_Add(PF_MSG_DRAWS, tSeg);
    }
    return drew;
}

/* 原版消息链表只做渲染; 单机未接管战役框时先画它, 再叠自定义 UI。
 * 0x5D4A94 的 ECX 是链表头, +0x2C 为 Draw_All(bool)。 */
static int DrawNativeMessagesBelowUI(void* regs)
{
    typedef void (__attribute__((thiscall)) *DrawAllFn)(void*, int);
    void* list;
    void** vt;
    if (OU_IsMP() || MsgText_Enabled() || !regs) return 0;
    list = *(void**)((char*)regs + OFF_REG_ECX);
    if (!IsPlausiblePtr(list)) return 0;
    vt = *(void***)list;
    if (!IsPlausiblePtr(vt)) return 0;
    ((DrawAllFn)vt[0x2C / sizeof(void*)])(list, 1);
    return 1;
}

/* ---------------- 每帧消息渲染 (0x5D4A94) ----------------
 * 唯一的消息帧出口: 各模块按层级从下往上叠画, 任一步失败都回退原版。
 * 绘制顺序 (后者压前者):
 *   1 MsgText    战役框 + 提示框 + 触发条绿框 (Composite)
 *   2 SWPanel    超武面板 (右下)
 *   3 SWSBar     超武侧栏 (右侧 4 列图标)
 *   4 智能中键    橡皮线/范围框 (armed/按住时才画)
 *   5 PowerDisplay 底部电量 (只写侧栏面, 层级在鼠标之下)
 *   6 ChatEdit   自定义聊天输入框 (顶层, 压住原生输入行) */
static DWORD MsgDrawBody(void* regs)
{
    void* surf;
    unsigned tick;
    int surfW, surfH, surfPitch;
    int bitLineH = 0, screenW = 0;
    int drew = 0, nativeDrew = 0;
    static int s_firstDraw = 1;

    /* 画中画离屏渲染期间: 若这条消息帧链路被二次进入, 会把 UI 文字画进小窗离屏面
     * (超武列表/操作提示/战役框等), 也会让 PiP_DrawOnComposite 递归。直接空转。 */
    if (PiP_InRender()) return 0;
    MOE_EnsureInit();
    MOE_SetPhase(MP_MSGDRAW);
    /* 缩小档: 渲染期 Composite/地图面被换成了 R 大的离屏面, 这里必须**先**还原成
     * 窗口面, 后面取到的 surf 才是 UI 该画的那张 (窗口面)。1x/放大档恒空操作。*/
    SB_RenderSwapOut();
    /* 截图: 此刻各档原图都齐了且还没画任何 UI (侧栏/底栏/刻度条/战役框/
     * 画中画/tooltip 都在后面); 顺带收上一批异步编码的结果。 */
    Shot_CapturePending();
    /* 存档缩略图: 同一时刻按墙钟节流缓存一张无 UI 视口图 (存档对话框挡住战场时用)。 */
    SaveShot_Tick();

    tick = GtTickNow();

    surf = *(void**)ADDR_SURF_COMPOSITE;
    if (!surf) { StatTick(tick, 5); return 0; }

    if (!g_Calibrated) Calibrate();

    surfW = GtSurfGet(surf, GtVT_GET_WIDTH);
    surfH = GtSurfGet(surf, GtVT_GET_HEIGHT);
    surfPitch = GtSurfGet(surf, GtVT_GET_PITCH);
    if (surfW <= 0 || surfH <= 0 || surfPitch <= 0) { StatTick(tick, 3); return 0; }
    /* 喂给缩放模块: 窗口 Composite 的尺寸。VecText 的"这块面是不是主画布"判据
     * (超武列表收表/拦截) 要用它, 且必须在**缩放没开**时也有值。*/
    SB_NoteWindowSurface(surf, surfW, surfH);
    {   /* 鼠标/底部 UI 的游戏坐标基准 = 渲染面 (窗口 Composite), 不是 Primary。
         * 虚拟分辨率/全屏上采样下 Primary 会被换成显示器尺寸 (如 2560x1600),
         * 那是上采样目标; 引擎的逻辑分辨率与所有面都是窗口尺寸 (如 1440x900)。
         * 拿 Primary 当基准会把鼠标整体放大 (2560/1440), 刻度条/暂停按钮也会
         * 锚到面外 (见 GtGameW 注释)。surf 已在上面校验过, 尺寸不变不重设。 */
        static int s_GameW = -1, s_GameH = -1;
        if (surfW != s_GameW || surfH != s_GameH)
        {
            s_GameW = surfW; s_GameH = surfH;
            GtSetGameSize(surfW, surfH);
        }
    }

    /* 缩放呈现 (UI 链之前): 改 Composite (它是上屏 blit 的源, 改 Primary 只闪一瞬)。
     * 缩小档的还原+铺图外+降采样在 AfterMap (0x4F451B) 做, 这样引擎 UI 不会落进大面;
     * 该钩没装上时才回退到这里跑。 */
    if (SB_In()) SB_CompositeMagnify();
    else if (SB_Out() && !g_AfterMapTramp) { SB_PaintVoid(); SB_CompositeDemagnify(); }

    /* 画中画小窗: 必须在这之后贴 (Composite 已是缩放呈现后的窗口面),
     * 否则被缩放模块一起放大/缩小。 */
    PiP_DrawOnComposite(surf);

    /* 箱子类型图标: 压在木箱上、UI 之下。整片被黑幕盖住时自己跳过 (见 CrateIcon.cpp)。 */
    if (CrateIcon_Draw(surf, surfW, surfH, surfPitch)) drew = 1;

    /* 收藏星星: 必须在 UI 层之前, 超武侧栏/面板要能盖住星 (星星只标单位位置,
     * 不该盖在面板上)。指向箭头相反, 画在 UI 层最后 (见下方 Fav_DrawArrows)。 */
    {
        long long tFav = Perf_Now();
        if (Fav_DrawStars(surf, surfW, surfH, surfPitch)) drew = 1;
        Perf_Add(PF_D_FAV, tFav);
    }

    nativeDrew = DrawNativeMessagesBelowUI(regs);
    drew |= nativeDrew;
    drew |= MOE_DrawUILayers(surf, surfW, surfH, surfPitch, &bitLineH, &screenW, NULL);

    {
    long long tSeg = Perf_Now(), tOne;
    /* 聊天输入框 (顶层)。ce_Active/CE_NoteSent 只由它驱动, 不接则颜色丢失。 */
    tOne = Perf_Now();
    {
        int ce;
        ce = ChatEdit_Frame(surf, bitLineH, screenW,
                            surfW, surfH, surfPitch);
        if (ce == 1) drew = 1;
    }
    Perf_Add(PF_T_CE, tOne);

    /* 底部电量: 只画侧栏面 (总开关 PowerBottom=0 即关)。 */
    tOne = Perf_Now();
    {
        int pwr = PowerDisplay_DrawSb();
        if (pwr < 0) { StatTick(tick, pwr == -1 ? 2 : 4); Perf_Add(PF_T_PWR, tOne); Perf_Add(PF_MSG_TAIL, tSeg); return nativeDrew ? ADDR_AFTER_MSGLIST_DRAW : 0; }
        if (pwr == 1) drew = 1;
    }
    Perf_Add(PF_T_PWR, tOne);

    /* 刻度条: 画在视图区之外的底部工具栏带子上 (A 之外 ⇒ 引擎的 blit 不会把它
     * 缩放, 也跟着一起上屏)。 */
    tOne = Perf_Now(); if (SB_DrawToComposite()) drew = 1;   Perf_Add(PF_T_SB, tOne);
    /* 暂停/步进/格网三按钮 (刻度条左侧, 启用后按过一次 F5 才画; 格网另带灰线)。 */
    tOne = Perf_Now(); if (PV_DrawToComposite()) drew = 1;   Perf_Add(PF_T_PV, tOne);
    /* 截图键 (刻度条左侧最外一格, 与暂停三键同为底栏按钮)。 */
    tOne = Perf_Now(); if (Shot_DrawToComposite()) drew = 1;  Perf_Add(PF_T_SHOT, tOne);
    /* 左下角选中信息面板 (压在视口上, 不遮底栏)。 */
    tOne = Perf_Now(); if (UP_Draw()) drew = 1;              Perf_Add(PF_D_UP, tOne);
    Perf_Add(PF_MSG_TAIL, tSeg);
    }

    if (!drew) { StatTick(tick, 1); return 0; }
    StatTick(tick, 0);    if (s_firstDraw)
    {
        char b1[16], b2[16], b3[16], buf[256];
        unsigned p = 0;
        s_firstDraw = 0;
        p = AppendCStr(buf, p, "draw: ok dual surf=", sizeof(buf));
        UtoA((unsigned)surfW, b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCh(buf, p, 'x', sizeof(buf));
        UtoA((unsigned)surfH, b2);
        p = AppendCStr(buf, p, b2, sizeof(buf));
        p = AppendCStr(buf, p, " pitch=", sizeof(buf));
        UtoA((unsigned)surfPitch, b3);
        p = AppendCStr(buf, p, b3, sizeof(buf));
        p = AppendCStr(buf, p, " game=", sizeof(buf));
        UtoA((unsigned)(GtGameW() < 0 ? 0 : GtGameW()), b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCh(buf, p, 'x', sizeof(buf));
        UtoA((unsigned)(GtGameH() < 0 ? 0 : GtGameH()), b2);
        p = AppendCStr(buf, p, b2, sizeof(buf));
        LogLine(buf);
    }
    /* 接管开即恒跳过原版, 不看本帧画没画出 (否则空帧原版闪一帧)。
     * 单机原版已在 UI 之前画过则不再重复; 其余未接管路径放行原版。 */
    if (nativeDrew || MsgText_Enabled()) return ADDR_AFTER_MSGLIST_DRAW;
    return 0;
}

/* 每帧消息渲染的导出入口: 只做 Perf 计时 + 帧计数, 原逻辑在 MsgDrawBody。
 * Perf_Frame 放这里是因为它每帧必过且只过一次 (MsgListEntry 兜底那条直接调
 * body, 不重复计数)。 */
extern "C" __declspec(dllexport) DWORD __cdecl MOExperience_MessageDrawHook(void* regs)
{
    long long tPf = Perf_Now();
    DWORD rc = MsgDrawBody(regs);
    Perf_Add(PF_MSG, tPf);
    Perf_Frame();
    /* 帧末清标记: 崩在"我们没标注的地方"时 phase 就该是 "-", 而不是上一帧
     * 某个渲染阶段的残值。历史环不受影响 (MP_NONE 不入环)。 */
    MOE_SetPhase(MP_NONE);
    return rc;
}

/* 消息帧兜底入口: 链表空时 0x5D4A94 走不到, 这里代跑整条链路。 */
extern "C" __declspec(dllexport) DWORD __cdecl MOExperience_MsgListEntry(void* regs)
{
    void* self;
    /* 取不到 this 按"非空"保守处理 (留给 0x5D4A94, 绝不崩)。 */
    self = regs ? *(void**)((char*)regs + OFF_REG_ECX) : NULL;
    if (self && IsPlausiblePtr(self) && *(void**)self) return 0;
    {
        static int s_logged = 0;
        if (!s_logged) { s_logged = 1; LogLine("green: engine list empty, render from entry"); }
    }
    /* 入口 ECX 是 MessageListClass, 不是 0x5D4A94 处的链表头。 */
    MOExperience_MessageDrawHook(NULL);
    return 0;
}

/* 滚轮: 超武侧栏优先 (悬停其上时), 否则战役框历史。 */
extern "C" __declspec(dllexport) DWORD __cdecl MOExperience_WheelHook(void* regs)
{
    int mx, my;
    unsigned wparam;

    MOE_EnsureInit();
    if (!GtMouseGameXY(&mx, &my)) return 0;

    wparam = *(unsigned*)((char*)regs + OFF_REG_ECX);
/* wparam 高位 (bit31) 为负 = 下滚。两框"上/下"语义相反, dir 反向传 (非 bug):
 * 战役框最新在下 (下滚 skip 减), 超武栏 0 项在上 (下滚 scroll 加)。 */
    if (UP_WheelIn(mx, my, (wparam & 0x80000000u) ? 1 : -1)) return 0;
    if (SWS_WheelIn(mx, my, (wparam & 0x80000000u) ? 1 : -1)) return 0;
    MsgText_WheelIn(mx, my, (wparam & 0x80000000u) ? 1 : 0);
    return 0;
}

/* 侧栏滚动: 悬停超武侧栏/战役框时跳过 (那一滚已分别给出去)。 */
extern "C" __declspec(dllexport) DWORD __cdecl MOExperience_SidebarHook(void* regs)
{
    int mx, my;
    (void)regs;
    MOE_EnsureInit();
    if (!GtMouseGameXY(&mx, &my)) return 0;
    if (SWS_OverBar(mx, my)) return ADDR_SKIP_SCROLL_SIDEBAR;
    if (MsgText_OverCamp(mx, my)) return ADDR_SKIP_SCROLL_SIDEBAR;
    return 0;
}

/* 崩溃现场捕获: 向量处理器 (不被覆盖), 只记致命异常, 照旧崩 (不改控制流)。 */
static volatile LONG g_CrashBusy = 0;

/* 把 base 起 n 个 dword 接在 buf 后 (读不了留空, 不做探测)。 */
static unsigned MOE_DumpWords(char* buf, unsigned p, unsigned base, int n,
                            unsigned cap)
{
    char b1[16];
    int i, ok;
    /* 跑在崩溃线程自己的栈上, [esp, esp+n*4) 必然可读, 无需探测。 */
    ok = ((base & 3u) == 0 && IsPlausiblePtr((void*)(size_t)base)) ? 1 : 0;
    for (i = 0; i < n; i++)
    {
        if (ok)
        {
            unsigned w = *(const unsigned*)((const unsigned char*)(size_t)base + i * 4);
            b1[0] = "0123456789ABCDEF"[(w >> 28) & 15];
            b1[1] = "0123456789ABCDEF"[(w >> 24) & 15];
            b1[2] = "0123456789ABCDEF"[(w >> 20) & 15];
            b1[3] = "0123456789ABCDEF"[(w >> 16) & 15];
            b1[4] = "0123456789ABCDEF"[(w >> 12) & 15];
            b1[5] = "0123456789ABCDEF"[(w >> 8) & 15];
            b1[6] = "0123456789ABCDEF"[(w >> 4) & 15];
            b1[7] = "0123456789ABCDEF"[w & 15];
            b1[8] = 0;
        }
        else b1[0] = 0;
        /* cap 传调用方缓冲区的真实大小 (传小了会被静默截断)。 */
        p = AppendCh(buf, p, ' ', cap);
        p = AppendCStr(buf, p, b1, cap);
        if (i == 7) p = AppendCh(buf, p, '|', cap);
    }
    return p;
}

/* 8 位大写十六进制 (无前缀), 崩溃日志里给模块内偏移用。 */
static void MOE_Hex(char* b, unsigned v)
{
    static const char* d = "0123456789ABCDEF";
    int i;
    for (i = 0; i < 8; i++) b[i] = d[(v >> ((7 - i) * 4)) & 15u];
    b[8] = 0;
}

/* [addr, addr+len) 是否整段可读 (已提交、非 GUARD/NOACCESS)。
 * 崩溃过滤器里读别人的指针必须走这道门 —— 工具链是 MinGW, 没有 __try。 */
static int MOE_Readable(unsigned addr, unsigned len)
{
    MEMORY_BASIC_INFORMATION mbi;
    unsigned end;
    if (addr < 0x10000u) return 0;
    end = addr + len;
    if (end < addr) return 0;
    while (addr < end)
    {
        if (!VirtualQuery((LPCVOID)(size_t)addr, &mbi, sizeof(mbi))) return 0;
        if (mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
        addr = (unsigned)((size_t)mbi.BaseAddress + mbi.RegionSize);
    }
    return 1;
}

/* 崩溃现场只读缓冲区间。BSurface +18 是长度，DSurface 同偏移是标志，
 * 后者必须从已锁定的 DirectDraw 描述读取 pitch，不能把标志当成长度。 */
static int MOE_SurfBuf(unsigned surf, unsigned* base, unsigned* size)
{
    unsigned vt, w, h, bpp, buf, sz;
    *base = 0;
    *size = 0;
    if (!MOE_Readable(surf, 0x20u)) return 0;
    vt = *(const unsigned*)(size_t)surf;
    w = *(const unsigned*)(size_t)(surf + 0x04u);
    h = *(const unsigned*)(size_t)(surf + 0x08u);
    bpp = *(const unsigned*)(size_t)(surf + 0x10u);
    buf = *(const unsigned*)(size_t)(surf + 0x14u);
    sz = *(const unsigned*)(size_t)(surf + 0x18u);
    if (vt == 0x7E85D4u)
    {
        unsigned desc, pitch;
        if (!MOE_Readable(surf, 0x24u)) return 0;
        desc = *(const unsigned*)(size_t)(surf + 0x20u);
        if (!MOE_Readable(desc, 0x28u)) return 0;
        pitch = *(const unsigned*)(size_t)(desc + 0x10u);
        if (pitch == 0 || pitch > 65536u || h > 16384u) return 0;
        sz = pitch * h;
    }
    if (vt < 0x400000u || vt >= 0x7FF00000u) return 0;   /* 虚表必须在代码段 */
    if (w > 8192u || h > 8192u || bpp > 4u) return 0;
    if (buf < 0x10000u || buf >= 0x7FF00000u) return 0;
    if (sz == 0 || sz > 0x40000000u) sz = w * h * (bpp ? bpp : 2u);
    *base = buf;
    *size = sz;
    return 1;
}

/* 模块表快照 (PEB Ldr 链表, 不用 psapi): 填 (base,size,name) 后返回个数。
 * 崩溃现场 GetModuleHandleExA 认不出的地址, 靠这张表判断"附近有没有模块"。 */
#define MOE_MODMAX 128
#define MOE_MODNAME 64
static int MOE_Modules(unsigned* bas, unsigned* szs, char (*nm)[MOE_MODNAME])
{
    unsigned peb, ldr, head, cur;
    int n = 0, guard = 0;
    __asm__ volatile ("movl %%fs:0x30, %0" : "=r"(peb));
    if (!peb || !MOE_Readable(peb + 0x0C, 4)) return 0;
    ldr = *(const unsigned*)(size_t)(peb + 0x0C);
    if (!ldr || !MOE_Readable(ldr + 0x0C, 4)) return 0;
    head = ldr + 0x0C;
    cur = *(const unsigned*)(size_t)head;
    while (cur && cur != head && n < MOE_MODMAX && guard++ < 512)
    {
        unsigned ns, len, bp, k, cnt;
        if (!MOE_Readable(cur + 0x18, 0x24)) break;
        bas[n] = *(const unsigned*)(size_t)(cur + 0x18);
        szs[n] = *(const unsigned*)(size_t)(cur + 0x20);
        ns = cur + 0x2C;                       /* LDR_DATA_TABLE_ENTRY.BaseDllName */
        len = *(const unsigned*)(size_t)ns;
        bp = *(const unsigned*)(size_t)(ns + 4);
        cnt = len / 2;
        if (cnt > MOE_MODNAME - 1) cnt = MOE_MODNAME - 1;
        if (!MOE_Readable(bp, cnt * 2)) cnt = 0;
        for (k = 0; k < cnt; k++)
        {
            unsigned short w = *(const unsigned short*)(size_t)(bp + k * 2);
            nm[n][k] = (char)(w & 0x7F);
        }
        nm[n][cnt] = 0;
        n++;
        cur = *(const unsigned*)(size_t)cur;    /* InLoadOrderLinks.Flink */
    }
    return n;
}

static unsigned s_CrBase[MOE_MODMAX];
static unsigned s_CrSize[MOE_MODMAX];
static char     s_CrName[MOE_MODMAX][MOE_MODNAME];
static int      s_CrN;

/* 名字包含比对 (只认小写 needle; 读进来的模块名按 0x7F 掩码截断过)。
 * 用子串而不是前缀, 这样任意变体命名都能命中。 */
static int MOE_NameContainsCI(const char* s, const char* lower_needle)
{
    int i, j;
    if (!lower_needle || !*lower_needle) return 1;
    for (i = 0; s[i]; i++)
    {
        for (j = 0; lower_needle[j]; j++)
        {
            char c = s[i + j];
            if (!c) return 0;
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != lower_needle[j]) break;
        }
        if (!lower_needle[j]) return 1;
    }
    return 0;
}

/* Phobos 的模块名随构建而变 (Phobos.dll / Phobos-build46.dll /
 * 任意含 "phobos" 的变体), 所以查子串且不区分大小写。 */
int MOE_PhobosLoaded(void)
{
    static int cached = -1;
    static unsigned bas[MOE_MODMAX];
    static unsigned szs[MOE_MODMAX];
    static char nms[MOE_MODMAX][MOE_MODNAME];
    int i, n;
    if (cached >= 0) return cached;
    n = MOE_Modules(bas, szs, nms);
    cached = 0;
    for (i = 0; i < n; i++)
    {
        if (MOE_NameContainsCI(nms[i], "phobos"))
        {
            cached = 1;
            break;
        }
    }
    return cached;
}

/* 值 v 落在哪个模块里: 返回模块名, *off = 模块内偏移。不在任何模块里返回
 * NULL (野地址/堆指针)。栈回溯、对象虚表归属共用这一处判定。 */
static const char* MOE_ModOf(unsigned v, unsigned* off)
{
    int k;
    if (v < 0x10000u) return NULL;
    for (k = 0; k < s_CrN; k++)
    {
        if (v - s_CrBase[k] < s_CrSize[k])
        {
            if (off) *off = v - s_CrBase[k];
            return s_CrName[k];
        }
    }
    return NULL;
}

/* 值是否落在任一已装载模块的映像内 (模块表首次调用建一次; 崩溃过滤器里也会建)。
 * 判对象虚表用: Ares 的虚表钩子会把它复制进 Ares.dll, 只判 exe 会全判野指针。 */
int MOE_InAnyModule(unsigned v)
{
    if (!s_CrN) s_CrN = MOE_Modules(s_CrBase, s_CrSize, s_CrName);
    return MOE_ModOf(v, NULL) ? 1 : 0;
}

/* 栈回溯单项: 追加 " i:label+off" (label 含冒号后的空格, self/exe 传 " MOE"/" exe",
 * 第三方传模块文件名)。每行 6 项, 满了先收行再重起表头 "CRASH: stk"。
 * col/n 跨项累计, 由调用方持句柄传入。
 * cap 必须是调用方缓冲区的真实大小: buf 在这一层是指针, sizeof(buf) 恒为 4,
 * 传错了 AppendCStr 会静默截断成 3 个字符。 */
static void StkOne(char* buf, unsigned cap, unsigned* p, int* col, int* n,
                   unsigned i, const char* label, unsigned off)
{
    char b1[16];
    if (*col == 6)
    {
        LogLine(buf);
        *p = 0;
        *p = AppendCStr(buf, *p, "CRASH: stk", cap);
        *col = 0;
    }
    *p = AppendCh(buf, *p, ' ', cap);
    UtoA(i, b1); *p = AppendCStr(buf, *p, b1, cap);
    *p = AppendCh(buf, *p, ':', cap);
    *p = AppendCStr(buf, *p, label, cap);
    *p = AppendCh(buf, *p, '+', cap);
    MOE_Hex(b1, off); *p = AppendCStr(buf, *p, b1, cap);
    (*col)++;
    (*n)++;
}

/* 内存块类型 (img/map/priv), 崩溃日志里两处归属判定共用。 */
static const char* MOE_MemType(const MEMORY_BASIC_INFORMATION* mb)
{
    if (mb->Type == MEM_IMAGE) return "img";
    if (mb->Type == MEM_MAPPED) return "map";
    if (mb->Type == MEM_PRIVATE) return "priv";
    return "?";
}

/* 把一个"可能是对象指针"的寄存器打出来: 虚表归属 + 头 0x20 字节。
 *   vt 落在模块里  → 活对象的布局还能对 (看哪个字段变垃圾)
 *   vt 不像代码/未对齐 → 这块已被回收复用 (读到的是别人的数据) */
static void CrObj(char* buf, unsigned cap, const char* tag, unsigned ptr)
{
    char b1[16];
    unsigned p = 0, vt = 0, off = 0, k;
    const char* mn;
    /* 只处理像用户态地址的值: -5 这种"被当成对象指针的计数"打了也是噪声。 */
    if (!ptr || ptr < 0x10000u || ptr >= 0x80000000u) return;
    p = AppendCStr(buf, p, "CRASH: obj ", cap);
    p = AppendCStr(buf, p, tag, cap);
    p = AppendCh(buf, p, '=', cap);
    MOE_Hex(b1, ptr); p = AppendCStr(buf, p, b1, cap);
    if (ptr & 3u)
    {
        /* 未对齐一定不是堆对象: 直接说明, 别去解引用 (会二次异常)。 */
        p = AppendCStr(buf, p, " unaligned", cap);
        LogLine(buf);
        return;
    }
    if (!MOE_Readable(ptr, 4))
    {
        p = AppendCStr(buf, p, " unreadable", cap);
        LogLine(buf);
        return;
    }
    vt = *(const unsigned*)(size_t)ptr;
    p = AppendCStr(buf, p, " vt=", cap);
    MOE_Hex(b1, vt); p = AppendCStr(buf, p, b1, cap);
    mn = MOE_ModOf(vt, &off);
    if (mn)
    {
        p = AppendCh(buf, p, ' ', cap);
        p = AppendCStr(buf, p, mn, cap);
        p = AppendCh(buf, p, '+', cap);
        MOE_Hex(b1, off); p = AppendCStr(buf, p, b1, cap);
    }
    else p = AppendCStr(buf, p, " vt-nomod", cap);
    {
        MEMORY_BASIC_INFORMATION mb;
        if (VirtualQuery((LPCVOID)(size_t)ptr, &mb, sizeof(mb)))
        {
            p = AppendCStr(buf, p, " ty=", cap);
            p = AppendCStr(buf, p, MOE_MemType(&mb), cap);
            p = AppendCStr(buf, p, " alloc=", cap);
            MOE_Hex(b1, (unsigned)(size_t)mb.AllocationBase);
            p = AppendCStr(buf, p, b1, cap);
        }
    }
    LogLine(buf);
    /* 头 8 个 dword 单独一行, 方便和 YRpp 布局逐字段对。 */
    p = 0;
    p = AppendCStr(buf, p, "CRASH:   hdr ", cap);
    p = AppendCStr(buf, p, tag, cap);
    for (k = 0; k < 8; k++)
    {
        unsigned w;
        if (!MOE_Readable(ptr + k * 4, 4)) break;
        w = *(const unsigned*)(size_t)(ptr + k * 4);
        p = AppendCh(buf, p, ' ', cap);
        MOE_Hex(b1, w); p = AppendCStr(buf, p, b1, cap);
    }
    LogLine(buf);
}

static LONG CALLBACK Moe_CrashFilter(EXCEPTION_POINTERS* ep)
{
    char b1[16], buf[512];
    unsigned p = 0;
    EXCEPTION_RECORD* r;
    const unsigned char* code;
    HMODULE mod;
    char name[64];
    unsigned i;
    int fatal, readable;

    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    r = ep->ExceptionRecord;
    fatal = (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
         || (r->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION)
         || (r->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO)
         || (r->ExceptionCode == EXCEPTION_INT_OVERFLOW)
         || (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
         || (r->ExceptionCode == EXCEPTION_PRIV_INSTRUCTION);
    if (!fatal) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedCompareExchange(&g_CrashBusy, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    /* 先把"崩前日志环"冻住: 下面自己写的 CRASH 行也会进环, 不冻就把前因冲掉了。 */
    g_GtTrailFreeze = 1;
    GtEnsureLog();
    /* 模块表先建好: 栈回溯、虚表归属、EIP 归属都查这张表。 */
    s_CrN = MOE_Modules(s_CrBase, s_CrSize, s_CrName);
    code = (const unsigned char*)r->ExceptionAddress;
    if (g_Log)
    {
        /* 块首: 版本 + 进程 + 帧号 + 运行时长。轮转时靠这一行的标记认出整段现场
         * (GtKeepCrash), 所以它必须是本段第一行。 */
        p = 0;
        p = AppendCStr(buf, p, GT_CRASH_MARK, sizeof(buf));
        p = AppendCh(buf, p, ' ', sizeof(buf));
        p = AppendCStr(buf, p, MOE_VERSION, sizeof(buf));
        p = AppendCStr(buf, p, " pid=", sizeof(buf));
        UtoA((unsigned)GetCurrentProcessId(), b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " fr=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_FRAME, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " up=", sizeof(buf));
        UtoA((unsigned)GetTickCount(), b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " ====", sizeof(buf));
        LogLine(buf);
        /* 崩前 12 行日志 (最老 -> 最新), 冻结时的快照。 */
        {
            int k;
            for (k = 0; k < GT_TRAIL_N; k++)
            {
                unsigned idx = (g_GtTrailSeq + (unsigned)k) % GT_TRAIL_N;
                if (!g_GtTrail[idx][0]) continue;
                p = 0;
                p = AppendCStr(buf, p, "CRASH: pre ", sizeof(buf));
                p = AppendCStr(buf, p, g_GtTrail[idx], sizeof(buf));
                LogLine(buf);
            }
        }
        p = 0;
        p = AppendCStr(buf, p, "CRASH: code=", sizeof(buf));
        UtoA((unsigned)r->ExceptionCode, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " addr=", sizeof(buf));
        UtoA((unsigned)(size_t)r->ExceptionAddress, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " tid=", sizeof(buf));
        UtoA((unsigned)GetCurrentThreadId(), b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        /* 访问类型 (只有访问违例有): ExceptionInformation[0] 0=读 1=写 8=执行。 */
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 1)
            p = AppendCStr(buf, p,
                r->ExceptionInformation[0] == 1 ? " (write)"
              : (r->ExceptionInformation[0] == 8 ? " (exec)" : " (read)"), sizeof(buf));
        /* 出错的数据地址 (读/写的目标, 不是"读写标志")。 */
        if (r->NumberParameters >= 2)
        {
            p = AppendCStr(buf, p, " tgt=", sizeof(buf));
            UtoA((unsigned)(size_t)r->ExceptionInformation[1], b1);
            p = AppendCStr(buf, p, b1, sizeof(buf));
        }
        LogLine(buf);

        p = 0;
        p = AppendCStr(buf, p, "CRASH: eax=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Eax, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " ecx=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Ecx, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " edx=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Edx, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " esp=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Esp, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " ebx=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Ebx, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " esi=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Esi, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " edi=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Edi, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " ebp=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Ebp, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " eip=", sizeof(buf));
        UtoA((unsigned)(size_t)ep->ContextRecord->Eip, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " fr=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_FRAME, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        LogLine(buf);

        /* 阶段: 当前值 + 最近 8 次历史 (@后是距崩溃的毫秒), 见 MOE_SetPhase。 */
        p = 0;
        p = AppendCStr(buf, p, "MOE: phase=", sizeof(buf));
        p = AppendCStr(buf, p, MOE_PhaseName(g_MoePhase), sizeof(buf));
        p = AppendCStr(buf, p, " hist", sizeof(buf));
        {
            unsigned now = (unsigned)GetTickCount();
            int k;
            for (k = 0; k < MP_HIST; k++)
            {
                unsigned id = 0, at = 0;
                if (!MOE_PhaseHist(k, &id, &at)) break;
                p = AppendCh(buf, p, ' ', sizeof(buf));
                p = AppendCStr(buf, p, MOE_PhaseName(id), sizeof(buf));
                p = AppendCh(buf, p, '@', sizeof(buf));
                UtoA((now >= at) ? (now - at) : 0u, b1);
                p = AppendCStr(buf, p, b1, sizeof(buf));
            }
        }
        LogLine(buf);
        /* esp 起 24 个 dword 原样 (符号化的链在下面 CRASH: ebp / CRASH: stk)。 */
        p = 0;
        p = AppendCStr(buf, p, "MOE: esp=", sizeof(buf));
        p = MOE_DumpWords(buf, p, (unsigned)(size_t)ep->ContextRecord->Esp, 24,
                             sizeof(buf));
        LogLine(buf);

        /* 寄存器当对象指针看: 虚表归属 + 头 0x20 字节。分辨"对象已被回收"
         * (vt 不是代码段/未对齐) 还是"只有一个字段被写坏"。 */
        CrObj(buf, sizeof(buf), "eax", (unsigned)(size_t)ep->ContextRecord->Eax);
        CrObj(buf, sizeof(buf), "ebx", (unsigned)(size_t)ep->ContextRecord->Ebx);
        CrObj(buf, sizeof(buf), "ecx", (unsigned)(size_t)ep->ContextRecord->Ecx);
        CrObj(buf, sizeof(buf), "edx", (unsigned)(size_t)ep->ContextRecord->Edx);
        CrObj(buf, sizeof(buf), "esi", (unsigned)(size_t)ep->ContextRecord->Esi);
        CrObj(buf, sizeof(buf), "edi", (unsigned)(size_t)ep->ContextRecord->Edi);
        /* 输入/Gadget 全局: 崩在 0x6539D0 地图点击链时看哪个控件指针失效。 */
        CrObj(buf, sizeof(buf), "inp", *(const unsigned*)(size_t)ADDR_INPUT_OBJ);
        CrObj(buf, sizeof(buf), "gc", *(const unsigned*)(size_t)ADDR_GADGET_CUR);
        CrObj(buf, sizeof(buf), "gl", *(const unsigned*)(size_t)ADDR_GADGET_LAST);
        CrObj(buf, sizeof(buf), "gp", *(const unsigned*)(size_t)ADDR_GADGET_CAPTURE);
        CrObj(buf, sizeof(buf), "mapg", (unsigned)ADDR_MAP_GADGET);

        /* 面快照 (只读 5 个引擎全局 + 我们 4 个面的指针整数, 零解引用):
         * 判断崩溃现场的面是不是我们的 (泄漏残留/退休面/野面)。 */
        p = 0;
        p = AppendCStr(buf, p, "MOE: surf sb=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_SURF_SIDEBAR, b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " alt=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_SURF_ALT, b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " cur=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_SURF_TEMP, b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " comp=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_SURF_COMPOSITE, b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        p = AppendCStr(buf, p, " map=", sizeof(buf));
        UtoA(*(const unsigned*)(size_t)ADDR_SURF_MAP, b1);
        p = AppendCStr(buf, p, b1, sizeof(buf));
        SB_AppendCrashSurfs(buf, &p, sizeof(buf));
        LogLine(buf);

        /* 面缓冲区间 + tgt 落在哪张缓冲里 (或哪张都不在)。
         *   tgtin=sb   → 崩在写/读**当前侧栏面**的缓冲 (面本身失效或裁剪越界)
         *   tgtin=comp → 崩在合成面 (缩放档/全屏模式)
         *   tgtin=none → 不是这两张面: 更可能是已释放的旧面缓冲 / 我们的块 / 第三方
         * 这一条就是崩单里 0x00125CB4、0x1B480A 缺的那半个证据。 */
        {
            unsigned sbv = *(const unsigned*)(size_t)ADDR_SURF_SIDEBAR;
            unsigned cpv = *(const unsigned*)(size_t)ADDR_SURF_COMPOSITE;
            unsigned b0 = 0, s0 = 0, b2 = 0, s2 = 0, tg = 0;
            int have0, have2;
            if (r->NumberParameters >= 2)
                tg = (unsigned)(size_t)r->ExceptionInformation[1];
            have0 = MOE_SurfBuf(sbv, &b0, &s0);
            have2 = MOE_SurfBuf(cpv, &b2, &s2);
            p = 0;
            p = AppendCStr(buf, p, "MOE: buf sb=", sizeof(buf));
            if (have0) { MOE_Hex(b1, b0); p = AppendCStr(buf, p, b1, sizeof(buf));
                         p = AppendCh(buf, p, '+', sizeof(buf));
                         UtoA(s0, b1); p = AppendCStr(buf, p, b1, sizeof(buf)); }
            else p = AppendCStr(buf, p, "?", sizeof(buf));
            p = AppendCStr(buf, p, " comp=", sizeof(buf));
            if (have2) { MOE_Hex(b1, b2); p = AppendCStr(buf, p, b1, sizeof(buf));
                         p = AppendCh(buf, p, '+', sizeof(buf));
                         UtoA(s2, b1); p = AppendCStr(buf, p, b1, sizeof(buf)); }
            else p = AppendCStr(buf, p, "?", sizeof(buf));
            p = AppendCStr(buf, p, " tgtin=", sizeof(buf));
            if (tg && have0 && tg >= b0 && tg < b0 + s0)
                p = AppendCStr(buf, p, "sb", sizeof(buf));
            else if (tg && have2 && tg >= b2 && tg < b2 + s2)
                p = AppendCStr(buf, p, "comp", sizeof(buf));
            else p = AppendCStr(buf, p, "none", sizeof(buf));
            LogLine(buf);
        }

        /* 数据地址归属: 落在侧栏自有缓冲里 = 我们先写坏了自己的图, 与引擎无关;
         * none = 引擎面/第三方 dll/野指针。崩单里靠这条一眼分流。 */
        if (r->NumberParameters >= 2)
        {
            p = 0;
            p = AppendCStr(buf, p, "MOE: own=", sizeof(buf));
            p = AppendCStr(buf, p,
                SWS_WhoOwns((unsigned)(size_t)r->ExceptionInformation[1]),
                sizeof(buf));
            LogLine(buf);
        }

        /* 引擎状态 + 规划路径表 (HouseClass::PlanningPaths[12])。
         * 0x5023B0 GetPlanningWaypointAt 遍历这张表, 缺槽就 new(0x40)。
         * 12 个槽全打出来: 分清"整表没初始化"还是"只坏了一格", 不用翻存档。 */
        {
            unsigned house = *(const unsigned*)(size_t)ADDR_CURPLAYER;
            p = 0;
            p = AppendCStr(buf, p, "MOE: eng mode=", sizeof(buf));
            UtoA(*(const unsigned*)(size_t)ADDR_GAMEMODE, b1);
            p = AppendCStr(buf, p, b1, sizeof(buf));
            p = AppendCStr(buf, p, " scen=", sizeof(buf));
            MOE_Hex(b1, *(const unsigned*)(size_t)ADDR_SCENARIO);
            p = AppendCStr(buf, p, b1, sizeof(buf));
            p = AppendCStr(buf, p, " plan=", sizeof(buf));
            MOE_Hex(b1, *(const unsigned*)(size_t)ADDR_PLANMODE);
            p = AppendCStr(buf, p, b1, sizeof(buf));
            p = AppendCStr(buf, p, " house=", sizeof(buf));
            MOE_Hex(b1, house);
            p = AppendCStr(buf, p, b1, sizeof(buf));
            LogLine(buf);

            if (house && house < 0x7FF00000u && !(house & 3u) &&
                MOE_Readable(house + OFF_HOUSE_PLANPATHS, HOUSE_PLANPATH_N * 4u))
            {
                p = 0;
                p = AppendCStr(buf, p, "MOE: ppath", sizeof(buf));
                for (i = 0; i < HOUSE_PLANPATH_N; i++)
                {
                    unsigned v = *(const unsigned*)(size_t)(house + OFF_HOUSE_PLANPATHS + i * 4u);
                    p = AppendCh(buf, p, ' ', sizeof(buf));
                    MOE_Hex(b1, v);
                    p = AppendCStr(buf, p, b1, sizeof(buf));
                    if (v && (v & 3u)) p = AppendCh(buf, p, '!', sizeof(buf));  /* != 对齐值 */
                }
                LogLine(buf);
            }
        }

        /* 故障点所在模块 + 前后 8 字节 (野跳转时读字节会二次异常, 先判可读)。 */
        name[0] = 0;
        mod = NULL;
        {
            unsigned ea = (unsigned)(size_t)r->ExceptionAddress;
            /* 只做区间判断挡不住未提交的地址 (野函数指针常落在 0x61xxxxxx
             * 这种空洞), 必须问 VirtualQuery 才能安全读指令字节。 */
            readable = MOE_Readable(ea, 8u);
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                (LPCSTR)(size_t)ea, &mod) && mod)
                GetModuleFileNameA(mod, name, sizeof(name));
        }
        p = 0;
        p = AppendCStr(buf, p, "CRASH: mod=", sizeof(buf));
        p = AppendCStr(buf, p, name, sizeof(buf));
        p = AppendCStr(buf, p, " base=", sizeof(buf));
        UtoA((unsigned)(size_t)mod, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
        /* 模块内偏移 (0x 前缀): 对别人的构建拿偏移比对最省事 (基址每次不同)。 */
        if (mod)
        {
            MOE_Hex(b1, (unsigned)(size_t)r->ExceptionAddress - (unsigned)(size_t)mod);
            p = AppendCStr(buf, p, " off=0x", sizeof(buf));
            p = AppendCStr(buf, p, b1, sizeof(buf));
        }
        p = AppendCStr(buf, p, " at", sizeof(buf));
        for (i = 0; readable && i < 8; i++)
        {
            b1[0] = "0123456789ABCDEF"[(code[i] >> 4) & 15];
            b1[1] = "0123456789ABCDEF"[code[i] & 15];
            b1[2] = 0;
            p = AppendCStr(buf, p, " ", sizeof(buf));
            p = AppendCStr(buf, p, b1, sizeof(buf));
        }
        LogLine(buf);

        /* EIP 归属 (模块表已在处理入口建好)。mod= 那一行已经给出模块与偏移时这里
         * 只剩重复, 只在认不出模块 (野跳转 / 手工映射的映像) 时才补:
         *   eipin   模块表里认得出, 但 GetModuleHandleExA 不认 (自建映像)
         *   eip near 谁都不在, 报最近的模块与间隙 */
        if (!mod)
        {
            unsigned ea = (unsigned)(size_t)r->ExceptionAddress;
            unsigned bestGap = 0xFFFFFFFFu;
            int k, best = -1;
            for (k = 0; k < s_CrN; k++)
            {
                unsigned lo = s_CrBase[k], hi = lo + s_CrSize[k];
                unsigned gap = (ea >= lo && ea < hi) ? 0u
                             : ((ea < lo) ? (lo - ea) : (ea - hi));
                if (gap < bestGap) { bestGap = gap; best = k; }
            }
            if (best >= 0)
            {
                p = 0;
                if (!bestGap)
                {
                    p = AppendCStr(buf, p, "CRASH: eipin ", sizeof(buf));
                    p = AppendCStr(buf, p, s_CrName[best], sizeof(buf));
                    p = AppendCh(buf, p, '+', sizeof(buf));
                    MOE_Hex(b1, ea - s_CrBase[best]);
                }
                else
                {
                    p = AppendCStr(buf, p, "CRASH: eip near ", sizeof(buf));
                    p = AppendCStr(buf, p, s_CrName[best], sizeof(buf));
                    p = AppendCStr(buf, p, " gap=", sizeof(buf));
                    MOE_Hex(b1, bestGap);
                }
                p = AppendCStr(buf, p, b1, sizeof(buf));
                LogLine(buf);
            }
        }

        /* 野跳转 (EIP 不在任何模块里): 这块内存是谁的。
         *   ty=img  → 手工映射的映像
         *   ty=priv + alloc 64K 对齐 → 堆/自建缓冲: 函数指针或返回地址指进了数据
         *   ty=priv + alloc 未对齐  → 线程栈: 返回到被覆盖的栈内容上
         * 再附 16 字节原文, 可离线反汇编确认写的是哪个偏移。 */
        if (!mod && readable)
        {
            MEMORY_BASIC_INFORMATION mb;
            unsigned ea = (unsigned)(size_t)r->ExceptionAddress;
            if (VirtualQuery((LPCVOID)(size_t)ea, &mb, sizeof(mb)))
            {
                const char* pr = "?";
                unsigned ab = (unsigned)(size_t)mb.AllocationBase;
                switch (mb.Protect & 0xFFu)
                {
                case PAGE_NOACCESS: pr = "no"; break;
                case PAGE_READONLY: pr = "r"; break;
                case PAGE_READWRITE: pr = "rw"; break;
                case PAGE_WRITECOPY: pr = "wc"; break;
                case PAGE_EXECUTE: pr = "x"; break;
                case PAGE_EXECUTE_READ: pr = "rx"; break;
                case PAGE_EXECUTE_READWRITE: pr = "rwx"; break;
                case PAGE_EXECUTE_WRITECOPY: pr = "rwcx"; break;
                default: break;
                }
                p = 0;
                p = AppendCStr(buf, p, "CRASH: eipmem ty=", sizeof(buf));
                p = AppendCStr(buf, p, MOE_MemType(&mb), sizeof(buf));
                p = AppendCStr(buf, p, " pr=", sizeof(buf));
                p = AppendCStr(buf, p, pr, sizeof(buf));
                p = AppendCStr(buf, p, " alloc=", sizeof(buf));
                MOE_Hex(b1, ab); p = AppendCStr(buf, p, b1, sizeof(buf));
                p = AppendCStr(buf, p, " +", sizeof(buf));
                MOE_Hex(b1, ea - ab); p = AppendCStr(buf, p, b1, sizeof(buf));
                p = AppendCStr(buf, p, " reg=", sizeof(buf));
                MOE_Hex(b1, (unsigned)(size_t)mb.BaseAddress); p = AppendCStr(buf, p, b1, sizeof(buf));
                p = AppendCh(buf, p, '+', sizeof(buf));
                UtoA((unsigned)mb.RegionSize, b1); p = AppendCStr(buf, p, b1, sizeof(buf));
                LogLine(buf);

                if (MOE_Readable(ea, 16))
                {
                    p = 0;
                    p = AppendCStr(buf, p, "CRASH: eipcode", sizeof(buf));
                    for (i = 0; i < 16; i++)
                    {
                        b1[0] = "0123456789ABCDEF"[(((const unsigned char*)(size_t)ea)[i] >> 4) & 15];
                        b1[1] = "0123456789ABCDEF"[((const unsigned char*)(size_t)ea)[i] & 15];
                        b1[2] = 0;
                        p = AppendCh(buf, p, ' ', sizeof(buf));
                        p = AppendCStr(buf, p, b1, sizeof(buf));
                    }
                    LogLine(buf);
                }
            }
            else LogLine("CRASH: eipmem VirtualQuery failed");
        }

        /* 栈回溯, 两条链都留:
         *   ebp  精确帧 (每个帧的 [ebp+4] 就是返回地址);
         *   stk  原始扫描 (ESP 起 0x800 字节里落在模块内的字)。
         * ebp 被覆盖成野值时只有原始扫描能给出线索, 反之原始扫描会混进数据,
         * 所以两条并排写, 由读的人互相校正。 */
        {
            HMODULE self = GetModuleHandleA("MOExperience.dll");
            HMODULE exe = GetModuleHandleA(NULL);
            unsigned sp = (unsigned)(size_t)ep->ContextRecord->Esp;
            unsigned fp = (unsigned)(size_t)ep->ContextRecord->Ebp;
            int n = 0, col = 0;

            p = 0;
            p = AppendCStr(buf, p, "CRASH: mods exe=", sizeof(buf));
            MOE_Hex(b1, (unsigned)(size_t)exe); p = AppendCStr(buf, p, b1, sizeof(buf));
            p = AppendCStr(buf, p, " self=", sizeof(buf));
            MOE_Hex(b1, (unsigned)(size_t)self); p = AppendCStr(buf, p, b1, sizeof(buf));
            p = AppendCStr(buf, p, " ares=", sizeof(buf));
            MOE_Hex(b1, (unsigned)(size_t)GetModuleHandleA("Ares.dll"));
            p = AppendCStr(buf, p, b1, sizeof(buf));
            p = AppendCStr(buf, p, " al=", sizeof(buf));
            MOE_Hex(b1, (unsigned)(size_t)GetModuleHandleA("AutoLoad_nolog.dll"));
            p = AppendCStr(buf, p, b1, sizeof(buf));
            LogLine(buf);

            /* ebp 链: 只认可信帧 —— 4 对齐、落在 [sp, sp+0x4000)、整帧可读、
             * 返回地址落进某个模块、逐帧单调升高。一条不满足就停, 栈被覆盖后
             * 硬走下去只会给出假帧。 */
            p = 0;
            p = AppendCStr(buf, p, "CRASH: ebp", sizeof(buf));
            if ((fp & 3u) || fp < sp || fp - sp > 0x4000u || !MOE_Readable(fp, 8))
            {
                p = AppendCStr(buf, p, " <invalid", sizeof(buf));
                MOE_Hex(b1, fp); p = AppendCStr(buf, p, b1, sizeof(buf));
                p = AppendCh(buf, p, '>', sizeof(buf));
                LogLine(buf);
            }
            else
            {
                unsigned prev = sp;
                int k;
                for (k = 0; k < 6; k++)   /* 6 = 一行的容量, 别触发中途收行 */
                {
                    unsigned ret, off = 0, next;
                    const char* mn;
                    if (fp <= prev || !MOE_Readable(fp, 8)) break;
                    ret = *(const unsigned*)(size_t)(fp + 4);
                    mn = MOE_ModOf(ret, &off);
                    if (!mn) break;
                    StkOne(buf, sizeof(buf), &p, &col, &n, fp - sp, mn, off);
                    next = *(const unsigned*)(size_t)fp;
                    prev = fp;
                    fp = next;
                }
                if (col) LogLine(buf);
                else LogLine("CRASH: ebp <no frame>");
            }

            /* 原始扫描: 只扫已提交的那一段 (esp 贴着栈顶时直接扫满 0x800 会撞
             * 保护页, 二次异常一进来进程就没了, 现场全丢)。 */
            p = 0;
            p = AppendCStr(buf, p, "CRASH: stk", sizeof(buf));
            col = 0; n = 0;
            {
                MEMORY_BASIC_INFORMATION mb;
                unsigned lim = sp + 0x800u;
                if (VirtualQuery((LPCVOID)(size_t)sp, &mb, sizeof(mb)))
                {
                    unsigned e = (unsigned)((size_t)mb.BaseAddress + mb.RegionSize);
                    if (e > sp && e < lim) lim = e;
                }
                for (i = 0; i + 4u <= lim - sp && n < 24; i += 4)
                {
                    unsigned v = *(const unsigned*)(size_t)(sp + i);
                    unsigned off = 0;
                    const char* mn;
                    if (v < 0x10000u) continue;
                    mn = MOE_ModOf(v, &off);
                    if (!mn) continue;
                    StkOne(buf, sizeof(buf), &p, &col, &n, i, mn, off);
                }
            }
            if (col) LogLine(buf);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

extern "C" __declspec(dllexport) BOOL __stdcall DllMain(HINSTANCE h, DWORD reason, LPVOID res)
{
    (void)h; (void)res;
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(h);
        GtEnsureLog();
        MOE_LogHost();
        if (!MOE_HostIsGame()) return TRUE;
        AddVectoredExceptionHandler(1, Moe_CrashFilter);
        MOE_EnsureInit();
        VecText_Install();
        AirWay_Install();
        ChatEdit_Install();
        FM_Install();
    }
    return TRUE;
}
