#include <windows.h>
#include "EngineAddr.h"
#include "GdiText.h"
#include "Lang.h"
#include "OrderUtil.h"
#include "Replay.h"
#include "ScaleBar.h"
#include "UnitPanel.h"

namespace {
constexpr unsigned kPlay = 2;
constexpr unsigned kHeaderBytes = 464;
constexpr DWORD kMaxBytes = 128 * 1024 * 1024;
constexpr DWORD kContainerMagic = 0x35524F4D; // MOR5
constexpr DWORD kContainerVersion = 4;
constexpr DWORD kChunkMagic = 0x3148434D; // MCH1
constexpr DWORD kChunkTarget = 128 * 1024;
constexpr DWORD kFrameHeaderBytes = 24;
constexpr DWORD kFrameChecksumsBytes = 4 * sizeof(DWORD);
struct ClickMarker { DWORD type; int position[3]; };
constexpr DWORD kMaxClickMarkers = 4096;
constexpr DWORD kMinFrameBytes = 2 * sizeof(DWORD) + kFrameHeaderBytes + sizeof(DWORD) + kFrameChecksumsBytes;
constexpr DWORD kInitialRandomBytes = 2 * SIZE_SCEN_RANDOM;
constexpr DWORD kMaxFrameBytes = kInitialRandomBytes + kMinFrameBytes + 4096 * 4 +
                                 DO_CAP * EVT_SIZE + kMaxClickMarkers * sizeof(ClickMarker);
constexpr DWORD kChunkMaxRaw = kMaxFrameBytes;
constexpr DWORD kChunkMaxComp = kChunkMaxRaw + kChunkMaxRaw / 255 + 64;
constexpr DWORD kMagic = 0x31524F4D; // MOR1: 战役原生录制
constexpr DWORD kCaptureMagic = 0x32524F4D; // MOR2: 无起点归档
constexpr DWORD kSaveMagic = 0x33524F4D; // MOR3: 存档起点
constexpr DWORD kSkirmishMagic = 0x34524F4D; // MOR4: 遭遇战起点
constexpr DWORD kMaxMapBytes = 2 * 1024 * 1024;
constexpr DWORD kSnapshotCap = 5120;
constexpr DWORD kPatchCap = 64 * 1024;
constexpr DWORD kConfigBytes = SIZE_SESSION_CONFIG;
constexpr DWORD kNodeBytes = SIZE_NODE_NAME;
constexpr DWORD kMaxHouses = 16;
constexpr char kPlayScenarioName[] = "MOE_RPLY.ini";
constexpr char kDirectory[] = "\\MOExperienceReplays";
constexpr int kDefaultMinSeconds = 30;

struct Footer
{
    DWORD magic;
    int campaign;
    DWORD difficulty[2];
    DWORD special;
    DWORD checksum;
};
static_assert(sizeof(Footer) == 24, "MOR1 metadata layout");

struct SaveReference
{
    char path[MAX_PATH];
    DWORD bytes;
    DWORD checksum;
};
static_assert(sizeof(SaveReference) == 268, "MOR3 save reference layout");

struct ReplayInfo
{
    Footer footer;
    SaveReference save;
    SaveReference map;
    unsigned frames;
    bool hasSave;
    bool hasSkirmish;
};

// 文件布局: 固定头 + 464 字节引擎录像头 + 附加元数据(存档引用或遭遇战起点) + 分段数据。
// 基本信息全部在文件前部，之后每段独立压缩/校验，异常退出时已写完的分段仍可使用。
struct ContainerHeader
{
    DWORD magic;
    DWORD version;
    DWORD kind;
    int campaign;
    DWORD difficulty0;
    DWORD difficulty1;
    DWORD special;
    DWORD flags;
    DWORD extraSize;
    DWORD engineHeaderSize;
    DWORD checksum;
};
static_assert(sizeof(ContainerHeader) == 44, "MOR5 header layout");

struct ChunkHeader
{
    DWORD magic;
    DWORD rawSize;
    DWORD compSize;
    DWORD frames;
    DWORD frameBase;
    DWORD checksum;
};
static_assert(sizeof(ChunkHeader) == 24, "MCH1 header layout");

// MOR4 在帧流后、Footer 前存一份遭遇战起点: 原地图指针 + 开局设置快照 +
// 客户端合并进临时地图 INI 的补丁小节 (只存被改动或新增的小节)。
struct SkirmishSnapshotHeader
{
    DWORD configSize;
    DWORD houseCount;
    DWORD color;
    DWORD reserved;
};
static_assert(sizeof(SkirmishSnapshotHeader) == 16, "snapshot header");

struct SkirmishBlock
{
    SaveReference map;
    DWORD snapshotSize;
    DWORD patchSize;
};
static_assert(sizeof(SkirmishBlock) == 276, "MOR4 block header");
constexpr DWORD kMaxBlock = sizeof(SkirmishBlock) + kSnapshotCap + kPatchCap;

constexpr DWORD kTopologyMagic = 0x31504F54u; // TOP1
constexpr DWORD kResolvedSkirmish = 1;
constexpr DWORD kSkirmishSlots = 8;
constexpr DWORD kAISlotsBytes = 5 * kSkirmishSlots * sizeof(int);
#pragma pack(push, 1)
struct SkirmishTopology
{
    DWORD magic;
    DWORD houseCount;
    DWORD version;
    DWORD reserved;
    DWORD spawn[8];
    DWORD center[8];
    DWORD houseIndices[8];
    DWORD homeCells[8];
    BYTE rng[SIZE_SCEN_RANDOM];
};

struct SkirmishDiplomacy
{
    DWORD houseCount;
    int startPoints[kSkirmishSlots];
    DWORD allies[kSkirmishSlots];
    DWORD startingAllies[kSkirmishSlots];
};

struct SkirmishTopologyV2
{
    SkirmishTopology topology;
    SkirmishDiplomacy early;
    SkirmishDiplomacy late;
    DWORD extraHouseIndices[kSkirmishSlots];
    BYTE scenarioRandom[SIZE_SCEN_RANDOM];
    BYTE globalRandom[SIZE_SCEN_RANDOM];
};
#pragma pack(pop)
static_assert(sizeof(SkirmishTopology) == 1156, "TOP1 v1 layout");
static_assert(sizeof(SkirmishSnapshotHeader) + kConfigBytes + kSkirmishSlots * kNodeBytes +
              sizeof(SkirmishTopologyV2) <= kSnapshotCap, "skirmish snapshot capacity");

static wchar_t s_Recording[MAX_PATH];
static char s_Requested[MAX_PATH];
static SaveReference s_RequestedSave;
static unsigned s_RequestedFrames;
static char s_PlayPath[MAX_PATH];
static wchar_t s_Title[46];
static ULONGLONG s_RecordStarted;
static int s_AutoRecord = -1;
static int s_MinSeconds = -1;
static int s_GlobalView = -1;
static Footer s_Metadata;
static SaveReference s_LoadedSave;
static DWORD s_LoadedFrame;
static SaveReference s_RecordingSave;
static bool s_LoadingPlayback;
static bool s_SaveUnavailable;
static HANDLE s_File;
static bool s_Attempted;
static bool s_FromSave;
static DWORD s_Frame;
static DWORD s_NextFrame;
static DWORD s_FrameBytes;
static DWORD s_WrittenBytes;
static DWORD s_ChunkBytes;
static DWORD s_ChunkFrames;
static DWORD s_FlushedFrames;
static DWORD s_RecordFrames;
alignas(DWORD) static BYTE s_ChunkRaw[kChunkMaxRaw];
alignas(DWORD) static BYTE s_ReadRaw[kChunkMaxRaw];
alignas(DWORD) static BYTE s_PackOut[kChunkMaxComp];
static DWORD s_PackTable[1 << 15];
alignas(DWORD) static BYTE s_ReadExtra[kMaxBlock];
static DWORD s_InitialSpecial;
alignas(DWORD) static BYTE s_Snapshot[kSnapshotCap];
static DWORD s_SnapshotSize;
static bool s_SkirmishCaptured;
static char s_SkirmishMapPath[MAX_PATH];
static DWORD s_SkirmishMapBytes;
static DWORD s_SkirmishMapChecksum;
static char s_SkirmishScenario[MAX_PATH];
static SkirmishBlock s_LoadedBlock;
alignas(DWORD) static BYTE s_LoadedSnapshot[kSnapshotCap];
static BYTE s_SkirmishScenarioRandom[SIZE_SCEN_RANDOM];
static BYTE s_SkirmishGlobalRandom[SIZE_SCEN_RANDOM];
static DWORD s_SkirmishSeed;
static bool s_SkirmishInputsCaptured;
static BYTE s_LoadedPatch[kPatchCap];
static bool s_LoadedSkirmish;
static bool s_MapUnavailable;
static char s_PlayScenario[MAX_PATH];
alignas(DWORD) static BYTE s_PendingBlock[kMaxBlock];
static char s_MapText[kMaxMapBytes];
static char s_ScenarioText[kMaxMapBytes];
static char s_OutputText[kMaxMapBytes + kPatchCap + 4096];
alignas(DWORD) static BYTE s_Data[kMaxFrameBytes];
static ClickMarker s_ClickMarkers[kMaxClickMarkers];
static DWORD s_ClickMarkerCount;
static bool s_CaptureInputMarkers;
static unsigned s_PlayFrames;
static DWORD s_PlayFirstFrame;
static unsigned s_CheckpointMismatches;
static bool s_ReplacedSourceLogged;
static bool s_EventMismatchLogged;
static DWORD s_PlayEventNext;
static DWORD s_PlayEventEnd;
static unsigned s_OldOptions[0xB8 / 4];
static unsigned s_OldSpecial;
static unsigned s_OldBuildLevel;
static bool s_ViewRedraw;
static bool s_ViewKeyDown;
static bool s_EscWasDown;
static bool s_TabLbDown;
static bool s_Dragging;
static bool s_ViewerCamera;
static bool s_DrawGlobal;
static bool s_PickingObserverObject;
static bool s_ObserverLeftDown;
static bool s_ObserverRightDown;
static bool s_ObserverPanelDrag;
static void* s_ObserverObject;
static int s_ObserverObjectId;
static BYTE s_OldCoastAllowed;
static BYTE s_OldRightDrag;
static POINT s_OldRightAnchor;
constexpr DWORD kObserverPanel = 0x884B94u;
constexpr DWORD kObserverCount = 0x884CF8u;
constexpr DWORD kObserverHouse = 0xAC1198u;
constexpr char kSaveDirectory[] = "Saved Games\\";
static DWORD s_OldPanel[5 * 8];
static int s_OldPanelCount;
static bool s_ObserverPanel;

static void RestoreObserverPanel()
{
    if (!s_ObserverPanel) return;
    for (unsigned i = 0; i < sizeof(s_OldPanel) / sizeof(DWORD); ++i) ((DWORD*)kObserverPanel)[i] = s_OldPanel[i];
    *(int*)kObserverCount = s_OldPanelCount;
    s_ObserverPanel = false;
}

static void EndCameraDrag()
{
    if (!s_Dragging) return;
    auto* display = (BYTE*)ADDR_MAP_INSTANCE;
    BYTE& nativeDrag = display[OFF_SCROLL_RIGHT_DRAG];
    if (nativeDrag)
    {
        using RightRelease = void (__attribute__((thiscall)) *)(void*, const POINT*);
        ((RightRelease)ADDR_REPLAY_RIGHT_RELEASE)(display, &s_OldRightAnchor);
    }
    display[OFF_SCROLL_COAST_ALLOWED] = s_OldCoastAllowed;
    *(POINT*)(display + OFF_SCROLL_RIGHT_ANCHOR) = s_OldRightAnchor;
    nativeDrag = s_OldRightDrag;
    s_Dragging = false;
}

static unsigned& Flags() { return *(unsigned*)ADDR_REPLAY_FLAGS; }
static unsigned char* Scenario() { return *(unsigned char**)ADDR_SCENARIO; }
static bool Campaign() { return *(int*)ADDR_GAMEMODE == 0; }
static bool Offline() { return Campaign() || *(int*)ADDR_GAMEMODE == 5; }

static void SelectObserverObject(void* tactical, const Point2D& point)
{
    using Pick = void* (__attribute__((thiscall)) *)(void*, const Point2D*);
    using AsTechno = void* (__fastcall *)(void*);
    s_PickingObserverObject = true;
    void* object = ((Pick)0x6DA380u)(tactical, &point);
    s_PickingObserverObject = false;
    auto* techno = object ? (BYTE*)((AsTechno)0x40DD20u)(object) : NULL;
    s_ObserverObject = NULL;
    if (!OU_TechAliveRaw(techno)) return;

    using ObjectQuery = void* (__attribute__((thiscall)) *)(void*);
    auto** vtable = *(void***)techno;
    auto* type = (BYTE*)((ObjectQuery)vtable[0x84 / 4])(techno);
    using WhatAmI = int (__attribute__((thiscall)) *)(void*);
    if (!type || (((WhatAmI)vtable[0x2C / 4])(techno) == 6 && type[OFF_TYPE_INVISIBLE])) return;
    s_ObserverObjectId = OU_ObjId(techno);
    if (OU_PtrAliveRaw(techno, s_ObserverObjectId)) s_ObserverObject = techno;
}

static bool PollObserverSelection(void* tactical, bool focused, bool right)
{
    const bool left = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool pressed = left && !s_ObserverLeftDown;
    const bool rightPressed = right && !s_ObserverRightDown;
    s_ObserverLeftDown = left;
    s_ObserverRightDown = right;
    if (!focused || *(int*)ADDR_SPECIAL_DIALOG || (!pressed && !rightPressed)) return false;

    Point2D point;
    if (!GtMouseGameXY(&point.X, &point.Y)) return false;
    if (UP_ObserverClick(point.X, point.Y, pressed && !right, rightPressed)) return rightPressed;
    if (!pressed || right || !SB_PtInRawView(point.X, point.Y) || !SB_MapPoint(&point)) return false;
    const auto& view = *(const RectangleStruct*)ADDR_VIEWBOUNDS;
    point.X -= view.X;
    point.Y -= view.Y;
    if (point.X >= 0 && point.Y >= 0 && point.X < view.Width && point.Y < view.Height)
        SelectObserverObject(tactical, point);
    return false;
}

static bool Path(char* out, const char* name)
{
    const char* dir = GtGameDir();
    if (!*dir || lstrlenA(dir) + sizeof(kDirectory) + lstrlenA(name) + 1 >= MAX_PATH)
        return false;
    unsigned n = AppendCStr(out, 0, dir, MAX_PATH);
    n = AppendCStr(out, n, kDirectory, MAX_PATH);
    if (*name)
    {
        n = AppendCh(out, n, '\\', MAX_PATH);
        AppendCStr(out, n, name, MAX_PATH);
    }
    return true;
}

static bool WidePath(wchar_t* out, const wchar_t* name)
{
    char dir[MAX_PATH];
    if (!Path(dir, "")) return false;
    int n = MultiByteToWideChar(CP_ACP, 0, dir, -1, out, MAX_PATH);
    if (!n || n + lstrlenW(name) + 1 > MAX_PATH) return false;
    out[n - 1] = L'\\';
    lstrcpyW(out + n, name);
    return true;
}

static bool InvalidNameChar(wchar_t value)
{
    if (value < 32) return true;
    for (const wchar_t* bad = L"\\/:*?\"<>|"; *bad; ++bad)
        if (value == *bad) return true;
    return false;
}

static bool IsName(const wchar_t* name)
{
    int n = lstrlenW(name);
    if (n < 5 || n >= REPLAY_NAME_CAP || lstrcmpiW(name + n - 4, L".mor")) return false;
    for (const wchar_t* p = name; *p; ++p)
        if (InvalidNameChar(*p)) return false;
    return true;
}

static void ReplayTitle(const BYTE* scenario)
{
    // 优先地图自身的 [Basic] Name；UINameLoaded 在遭遇战里固定是“遭遇战游戏”。
    const wchar_t* title = (const wchar_t*)(scenario + OFF_SCEN_NAME);
    if (!*title) title = (const wchar_t*)(scenario + OFF_SCEN_UINAME_LOADED);
    if (*title) lstrcpynW(s_Title, title, 46);
    else
    {
        const char* file = (const char*)(scenario + 0x125C);
        const char* base = file;
        for (const char* p = file; *p; ++p) if (*p == '\\' || *p == '/') base = p + 1;
        wchar_t fallback[MAX_PATH];
        if (MultiByteToWideChar(CP_ACP, 0, base, -1, fallback, MAX_PATH))
        {
            wchar_t* ext = NULL;
            for (wchar_t* p = fallback; *p; ++p) if (*p == L'.') ext = p;
            if (ext) *ext = 0;
            lstrcpynW(s_Title, fallback, 46);
        }
        else s_Title[0] = 0;
    }
    for (wchar_t* p = s_Title; *p; ++p)
        if (InvalidNameChar(*p)) *p = L'-';
    if (!s_Title[0]) lstrcpyW(s_Title, L"Replay");
}

static DWORD Read32(const BYTE* p)
{
    return (DWORD)p[0] | ((DWORD)p[1] << 8) | ((DWORD)p[2] << 16) | ((DWORD)p[3] << 24);
}

static DWORD HashBytes(DWORD hash, const BYTE* bytes, DWORD size)
{
    for (DWORD i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

static void ReplayWorldHashes(DWORD& state, DWORD& identity)
{
    const DWORD arrays[] = { ADDR_BLD_ARR, ADDR_INF_ARR, ADDR_UNIT_ARR, ADDR_AIRCRAFT_ARR };
    state = identity = 2166136261u;
    for (DWORD addr : arrays)
    {
        const DWORD count = *(const DWORD*)(addr + OFF_VECTOR_COUNT);
        const auto* items = *(const BYTE* const**)(addr + OFF_VECTOR_ITEMS);
        state = HashBytes(state, (const BYTE*)&count, sizeof(count));
        for (DWORD i = 0; i < count; ++i)
        {
            const BYTE* object = items[i];
            if (!object) continue;
            state = HashBytes(state, object + OFF_HEALTH, sizeof(DWORD));
            state = HashBytes(state, object + OFF_OBJ_LOCATION, 3 * sizeof(DWORD));
            identity = HashBytes(identity, object + 0x10, sizeof(DWORD)); // AbstractClass::UniqueID
        }
    }
}

static bool HasSaveDirectory(const char* path, unsigned length)
{
    constexpr int prefixLength = sizeof(kSaveDirectory) - 1;
    return length >= prefixLength &&
           CompareStringA(LOCALE_INVARIANT, NORM_IGNORECASE, path, prefixLength,
                          kSaveDirectory, prefixLength) == CSTR_EQUAL;
}

static bool SavePathValid(const char* path)
{
    // Load_Game 使用 64 个宽字符的路径缓冲区。
    unsigned n = 0;
    while (n < 64 && path[n]) ++n;
    if (n < 5 || n >= 64 || lstrcmpiA(path + n - 4, ".sav")) return false;
    if (HasSaveDirectory(path, n)) path += sizeof(kSaveDirectory) - 1;
    if (*path == '.') return false;
    for (; *path; ++path)
        if ((unsigned char)*path < 32 || *path == '\\' || *path == '/' || *path == ':' || *path == '*' || *path == '?') return false;
    return true;
}

static bool FingerprintFullPath(const char* full, DWORD* bytes, DWORD* checksum)
{
    HANDLE file = CreateFileA(full, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length;
    bool ok = GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart <= 0xffffffffLL;
    DWORD hash = 2166136261u;
    if (ok)
    {
        BYTE buf[8192];
        DWORD remaining = (DWORD)length.QuadPart;
        while (remaining)
        {
            DWORD want = remaining < sizeof(buf) ? remaining : sizeof(buf), got;
            if (!ReadFile(file, buf, want, &got, NULL) || got != want) { ok = false; break; }
            hash = HashBytes(hash, buf, got);
            remaining -= got;
        }
    }
    CloseHandle(file);
    if (ok) { *bytes = (DWORD)length.QuadPart; *checksum = hash; }
    return ok;
}

static bool FingerprintSave(const char* path, DWORD* bytes, DWORD* checksum)
{
    if (!SavePathValid(path)) return false;
    char full[MAX_PATH];
    const char* dir = GtGameDir();
    if (!*dir || lstrlenA(dir) + lstrlenA(path) + 2 > MAX_PATH) return false;
    wsprintfA(full, "%s\\%s", dir, path);
    return FingerprintFullPath(full, bytes, checksum);
}

static bool SaveMatches(const SaveReference& save)
{
    DWORD size, checksum;
    return FingerprintSave(save.path, &size, &checksum) && size == save.bytes && checksum == save.checksum;
}

struct TextSection
{
    char name[64];
    DWORD nameLen;
    const char* start;
    DWORD len;
};

static bool MapPathValid(const char* path)
{
    DWORD len = 0;
    while (len < MAX_PATH && path[len]) ++len;
    if (len < 4 || len >= MAX_PATH) return false;
    for (DWORD i = 0; i < len; ++i)
    {
        unsigned char c = (unsigned char)path[i];
        if (c < 32 || c == '*' || c == '?' || c == '<' || c == '>' || c == '|' || c == '"') return false;
        if (c == ':' && i != 1) return false;
        if (c == '.' && i + 1 < len && path[i + 1] == '.' &&
            (i == 0 || path[i - 1] == '\\' || path[i - 1] == '/') &&
            (i + 2 == len || path[i + 2] == '\\' || path[i + 2] == '/')) return false;
    }
    return true;
}

static bool ResolveGameFile(const char* stored, char* out)
{
    const char* dir = GtGameDir();
    if (!dir || !*dir || !stored || !stored[0]) return false;
    DWORD len = lstrlenA(stored);
    if (len >= MAX_PATH) return false;
    bool absolute = len >= 3 && stored[1] == ':' && (stored[2] == '\\' || stored[2] == '/');
    if (!absolute && len >= 2 && stored[0] == '\\' && stored[1] == '\\') absolute = true;
    if (absolute) { lstrcpyA(out, stored); return true; }
    DWORD dl = lstrlenA(dir);
    if (dl + 1 + len + 1 > MAX_PATH) return false;
    wsprintfA(out, "%s\\%s", dir, stored);
    return true;
}

static DWORD ReadWholeFile(const char* full, char* out, DWORD cap)
{
    HANDLE file = CreateFileA(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER length;
    DWORD size = 0;
    if (GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart <= cap)
    {
        size = (DWORD)length.QuadPart;
        DWORD got = 0;
        if (!ReadFile(file, out, size, &got, NULL) || got != size) size = 0;
    }
    CloseHandle(file);
    return size;
}

static const char* FindLastText(const char* text, const char* needle)
{
    const char* last = NULL;
    DWORD nlen = lstrlenA(needle);
    if (!nlen) return NULL;
    for (const char* p = text; *p; ++p)
    {
        DWORD i = 0;
        while (i < nlen && p[i] && p[i] == needle[i]) ++i;
        if (i == nlen) last = p;
    }
    return last;
}

static void TrimCopy(char* out, DWORD cap, const char* s, DWORD len)
{
    while (len && (*s == ' ' || *s == '\t')) { ++s; --len; }
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r')) --len;
    if (len >= cap) len = cap - 1;
    for (DWORD i = 0; i < len; ++i) out[i] = s[i];
    out[len] = 0;
}

static bool FindClientMap(char* out)
{
    const char* dir = GtGameDir();
    if (!dir || !*dir) return false;
    char path[MAX_PATH];
    if (lstrlenA(dir) + 20 >= MAX_PATH) return false;
    wsprintfA(path, "%s\\Client\\client.log", dir);
    static char logText[256 * 1024];
    DWORD size = ReadWholeFile(path, logText, sizeof(logText) - 1);
    if (!size) return false;
    logText[size] = 0;
    const char* p = FindLastText(logText, "Loading map INI from ");
    if (!p) return false;
    p += 21;
    DWORD len = 0;
    while (p[len] && p[len] != '\r' && p[len] != '\n') ++len;
    char raw[MAX_PATH];
    TrimCopy(raw, sizeof(raw), p, len);
    for (DWORD i = 0; raw[i]; ++i) if (raw[i] == '/') raw[i] = '\\';
    const char* rel = raw;
    DWORD dl = lstrlenA(dir);
    if (CompareStringA(LOCALE_INVARIANT, NORM_IGNORECASE, raw, dl, dir, dl) == CSTR_EQUAL &&
        (raw[dl] == '\\' || raw[dl] == '/'))
    {
        rel = raw + dl;
        while (*rel == '\\' || *rel == '/') ++rel;
    }
    if (!MapPathValid(rel)) return false;
    lstrcpyA(out, rel);
    return true;
}

static bool CaptureSkirmishStart()
{
    s_SkirmishCaptured = false;
    s_SkirmishInputsCaptured = false;
    s_SnapshotSize = 0;
    s_SkirmishMapPath[0] = 0;
    const BYTE* vec = (const BYTE*)ADDR_SESSION_NODES;
    void* const* items = *(void* const* const*)(vec + OFF_VECTOR_ITEMS);
    DWORD count = *(const DWORD*)(vec + OFF_VECTOR_COUNT);
    if (!items || count < 1 || count > kMaxHouses)
    {
        LogLine("replay: skirmish start missing house slots");
        return false;
    }
    DWORD size = sizeof(SkirmishSnapshotHeader) + kConfigBytes + count * kNodeBytes;
    if (size > kSnapshotCap) return false;
    auto* header = (SkirmishSnapshotHeader*)s_Snapshot;
    header->configSize = kConfigBytes;
    header->houseCount = count;
    header->color = *(const DWORD*)ADDR_SESSION_COLOR;
    header->reserved = 0;
    memcpy(s_Snapshot + sizeof(SkirmishSnapshotHeader), (const void*)ADDR_SESSION_CONFIG, kConfigBytes);
    for (DWORD i = 0; i < count; ++i)
    {
        if (!items[i])
        {
            LogLine("replay: skirmish start has null house slot");
            return false;
        }
        memcpy(s_Snapshot + sizeof(SkirmishSnapshotHeader) + kConfigBytes + i * kNodeBytes, items[i], kNodeBytes);
    }
    if (!FindClientMap(s_SkirmishMapPath))
    {
        LogLine("replay: skirmish map path unavailable");
        return false;
    }
    char full[MAX_PATH];
    if (!ResolveGameFile(s_SkirmishMapPath, full) ||
        !FingerprintFullPath(full, &s_SkirmishMapBytes, &s_SkirmishMapChecksum))
    {
        LogLine("replay: skirmish map file unavailable");
        return false;
    }
    s_SnapshotSize = size;
    s_SkirmishCaptured = true;
    s_SkirmishSeed = *(const DWORD*)ADDR_REPLAY_SEED;
    memcpy(s_SkirmishScenarioRandom, Scenario() + OFF_SCEN_RANDOM, SIZE_SCEN_RANDOM);
    memcpy(s_SkirmishGlobalRandom, (const void*)ADDR_RANDOM_GLOBAL, SIZE_SCEN_RANDOM);
    return true;
}

static bool SameName(const char* a, DWORD alen, const char* b, DWORD blen)
{
    if (alen != blen) return false;
    return CompareStringA(LOCALE_INVARIANT, NORM_IGNORECASE, a, alen, b, blen) == CSTR_EQUAL;
}

static DWORD ParseSections(const char* text, DWORD size, TextSection* out, DWORD cap)
{
    DWORD count = 0;
    bool active = false;
    DWORD curStart = 0;
    char curName[64];
    DWORD curNameLen = 0;
    DWORD pos = 0;
    while (pos < size)
    {
        DWORD lineStart = pos;
        DWORD lineEnd = pos;
        while (lineEnd < size && text[lineEnd] != '\n') ++lineEnd;
        bool last = lineEnd >= size;
        DWORD end = lineEnd;
        if (end > lineStart && text[end - 1] == '\r') --end;
        DWORD s = lineStart;
        while (s < end && (text[s] == ' ' || text[s] == '\t')) ++s;
        if (s < end && text[s] == '[')
        {
            DWORD e = s + 1;
            while (e < end && text[e] != ']') ++e;
            if (e < end)
            {
                DWORD ns = s + 1, ne = e;
                while (ne > ns && (text[ne - 1] == ' ' || text[ne - 1] == '\t')) --ne;
                if (ne > ns && ne - ns < sizeof(curName))
                {
                    if (active)
                    {
                        if (count >= cap) return 0;
                        TextSection& sec = out[count++];
                        sec.start = text + curStart;
                        sec.len = lineStart - curStart;
                        sec.nameLen = curNameLen;
                        memcpy(sec.name, curName, curNameLen);
                        sec.name[curNameLen] = 0;
                    }
                    memcpy(curName, text + ns, ne - ns);
                    curNameLen = ne - ns;
                    curName[curNameLen] = 0;
                    curStart = lineStart;
                    active = true;
                }
            }
        }
        pos = last ? size : lineEnd + 1;
    }
    if (active)
    {
        if (count >= cap) return 0;
        TextSection& sec = out[count++];
        sec.start = text + curStart;
        sec.len = size - curStart;
        sec.nameLen = curNameLen;
        memcpy(sec.name, curName, curNameLen);
        sec.name[curNameLen] = 0;
    }
    return count;
}

static bool NextMeaningfulLine(const char* text, DWORD len, DWORD* pos, DWORD* ls, DWORD* le)
{
    while (*pos < len)
    {
        DWORD start = *pos;
        DWORD end = start;
        while (end < len && text[end] != '\n') ++end;
        *pos = end < len ? end + 1 : len;
        if (end > start && text[end - 1] == '\r') --end;
        while (start < end && (text[start] == ' ' || text[start] == '\t')) ++start;
        while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
        if (start == end || text[start] == ';') continue;
        *ls = start;
        *le = end;
        return true;
    }
    return false;
}

static bool SectionSame(const TextSection& a, const TextSection& b)
{
    DWORD pa = 0, pb = 0;
    while (pa < a.len && a.start[pa] != '\n') ++pa;
    if (pa < a.len) ++pa;
    while (pb < b.len && b.start[pb] != '\n') ++pb;
    if (pb < b.len) ++pb;
    for (;;)
    {
        DWORD as, ae, bs, be;
        bool ha = NextMeaningfulLine(a.start, a.len, &pa, &as, &ae);
        bool hb = NextMeaningfulLine(b.start, b.len, &pb, &bs, &be);
        if (!ha || !hb) return ha == hb;
        if (ae - as != be - bs) return false;
        for (DWORD i = 0; i < ae - as; ++i)
            if (a.start[as + i] != b.start[bs + i]) return false;
    }
}

static DWORD BuildPatch(const char* mapText, DWORD mapSize, const char* scenText, DWORD scenSize,
                        BYTE* out, DWORD cap)
{
    static TextSection mapSecs[256];
    static TextSection scenSecs[256];
    DWORD mapCount = ParseSections(mapText, mapSize, mapSecs, 256);
    DWORD scenCount = ParseSections(scenText, scenSize, scenSecs, 256);
    if (!mapCount || !scenCount) return 0;
    DWORD pos = 4;
    DWORD entries = 0;
    for (DWORD i = 0; i < scenCount; ++i)
    {
        const TextSection& s = scenSecs[i];
        DWORD found = 0xffffffffu;
        for (DWORD j = 0; j < mapCount; ++j)
            if (SameName(mapSecs[j].name, mapSecs[j].nameLen, s.name, s.nameLen)) { found = j; break; }
        if (found != 0xffffffffu && SectionSame(mapSecs[found], s)) continue;
        DWORD len = s.len;
        while (len && (s.start[len - 1] == '\n' || s.start[len - 1] == '\r' ||
                       s.start[len - 1] == ' ' || s.start[len - 1] == '\t')) --len;
        if (!len) continue;
        if (pos + 8 + len > cap) return 0;
        *(DWORD*)(out + pos) = 0; pos += 4;
        *(DWORD*)(out + pos) = len; pos += 4;
        memcpy(out + pos, s.start, len); pos += len;
        ++entries;
    }
    for (DWORD j = 0; j < mapCount; ++j)
    {
        const TextSection& m = mapSecs[j];
        bool found = false;
        for (DWORD i = 0; i < scenCount; ++i)
            if (SameName(m.name, m.nameLen, scenSecs[i].name, scenSecs[i].nameLen)) { found = true; break; }
        if (found) continue;
        if (pos + 8 + m.nameLen > cap) return 0;
        *(DWORD*)(out + pos) = 1; pos += 4;
        *(DWORD*)(out + pos) = m.nameLen; pos += 4;
        memcpy(out + pos, m.name, m.nameLen); pos += m.nameLen;
        ++entries;
    }
    *(DWORD*)out = entries;
    return pos;
}

static bool ValidatePatch(const BYTE* patch, DWORD size)
{
    if (size < 4) return false;
    DWORD count = Read32(patch);
    if (count > 512) return false;
    DWORD pos = 4;
    for (DWORD i = 0; i < count; ++i)
    {
        if (size - pos < 8) return false;
        DWORD kind = Read32(patch + pos);
        DWORD len = Read32(patch + pos + 4);
        pos += 8;
        if (kind > 1 || !len || len > size - pos) return false;
        if (kind == 1 && len >= 64) return false;
        if (kind == 0 && patch[pos] != '[') return false;
        pos += len;
    }
    return pos == size;
}

static bool ValidateSnapshot(const BYTE* snap, DWORD size)
{
    if (size < sizeof(SkirmishSnapshotHeader)) return false;
    const auto* h = (const SkirmishSnapshotHeader*)snap;
    if (h->configSize != kConfigBytes || h->houseCount < 1 || h->houseCount > kMaxHouses) return false;
    DWORD expect = sizeof(SkirmishSnapshotHeader) + kConfigBytes + h->houseCount * kNodeBytes;
    if (!h->reserved && size == expect) return true;
    if (!h->reserved && size == expect + sizeof(SkirmishTopology))
        return Read32(snap + expect) == kTopologyMagic;
    return h->reserved == kResolvedSkirmish && h->houseCount <= kSkirmishSlots &&
           size == expect + sizeof(SkirmishTopologyV2) &&
           Read32(snap + expect) == kTopologyMagic && Read32(snap + expect + 8) == 2;
}

static bool LoadSkirmishBlock(const BYTE* block, DWORD blockSize)
{
    s_LoadedSkirmish = false;
    if (blockSize < sizeof(SkirmishBlock)) return false;
    SkirmishBlock hdr;
    for (unsigned i = 0; i < sizeof(hdr.map.path); ++i) hdr.map.path[i] = (char)block[i];
    hdr.map.bytes = Read32(block + MAX_PATH);
    hdr.map.checksum = Read32(block + MAX_PATH + 4);
    hdr.snapshotSize = Read32(block + sizeof(SaveReference));
    hdr.patchSize = Read32(block + sizeof(SaveReference) + 4);
    if (!MapPathValid(hdr.map.path) || !hdr.map.bytes || !hdr.map.checksum) return false;
    if (hdr.snapshotSize > kSnapshotCap || hdr.patchSize > kPatchCap) return false;
    if (sizeof(SkirmishBlock) + hdr.snapshotSize + hdr.patchSize != blockSize) return false;
    const BYTE* snap = block + sizeof(SkirmishBlock);
    const BYTE* patch = snap + hdr.snapshotSize;
    if (!ValidateSnapshot(snap, hdr.snapshotSize)) return false;
    if (!ValidatePatch(patch, hdr.patchSize)) return false;
    s_LoadedBlock = hdr;
    memcpy(s_LoadedSnapshot, snap, hdr.snapshotSize);
    memcpy(s_LoadedPatch, patch, hdr.patchSize);
    s_LoadedSkirmish = true;
    return true;
}

static DWORD BuildSkirmishBlock()
{
    if (!s_SkirmishCaptured || !s_SnapshotSize || !s_SkirmishMapPath[0] || !s_SkirmishScenario[0]) return 0;
    if (((const SkirmishSnapshotHeader*)s_Snapshot)->reserved != kResolvedSkirmish) return 0;
    char full[MAX_PATH];
    DWORD bytes, checksum;
    if (!ResolveGameFile(s_SkirmishMapPath, full) ||
        !FingerprintFullPath(full, &bytes, &checksum) ||
        bytes != s_SkirmishMapBytes || checksum != s_SkirmishMapChecksum) return 0;
    DWORD mapSize = ReadWholeFile(full, s_MapText, kMaxMapBytes);
    if (!mapSize) return 0;
    const char* dir = GtGameDir();
    char scenFull[MAX_PATH];
    if (!dir || !*dir || lstrlenA(dir) + 1 + lstrlenA(s_SkirmishScenario) + 1 > MAX_PATH) return 0;
    wsprintfA(scenFull, "%s\\%s", dir, s_SkirmishScenario);
    DWORD scenSize = ReadWholeFile(scenFull, s_ScenarioText, kMaxMapBytes);
    if (!scenSize) return 0;
    BYTE* patch = s_PendingBlock + sizeof(SkirmishBlock) + s_SnapshotSize;
    DWORD patchSize = BuildPatch(s_MapText, mapSize, s_ScenarioText, scenSize, patch, kPatchCap);
    if (!patchSize) return 0;
    auto* hdr = (SkirmishBlock*)s_PendingBlock;
    memset(hdr, 0, sizeof(*hdr));
    for (unsigned i = 0; i < sizeof(hdr->map.path) - 1 && s_SkirmishMapPath[i]; ++i)
        hdr->map.path[i] = s_SkirmishMapPath[i];
    hdr->map.bytes = s_SkirmishMapBytes;
    hdr->map.checksum = s_SkirmishMapChecksum;
    hdr->snapshotSize = s_SnapshotSize;
    hdr->patchSize = patchSize;
    memcpy(s_PendingBlock + sizeof(SkirmishBlock), s_Snapshot, s_SnapshotSize);
    char log[96];
    wsprintfA(log, "replay: skirmish block snapshot=%u patch=%u", s_SnapshotSize, patchSize);
    LogLine(log);
    return sizeof(SkirmishBlock) + s_SnapshotSize + patchSize;
}

static bool BlockName(const BYTE* data, DWORD len, char* name, DWORD* nameLen)
{
    if (len < 3 || data[0] != '[') return false;
    DWORD i = 1;
    while (i < len && data[i] != ']') ++i;
    if (i >= len) return false;
    DWORD e = i;
    while (e > 1 && (data[e - 1] == ' ' || data[e - 1] == '\t')) --e;
    if (e <= 1 || e - 1 >= 64) return false;
    memcpy(name, data + 1, e - 1);
    *nameLen = e - 1;
    return true;
}

struct PatchItem
{
    DWORD kind;
    const BYTE* data;
    DWORD len;
};

static bool BuildSkirmishScenario()
{
    s_MapUnavailable = false;
    if (!s_LoadedSkirmish) return false;
    char full[MAX_PATH];
    DWORD bytes, checksum;
    if (!ResolveGameFile(s_LoadedBlock.map.path, full)) return false;
    if (!FingerprintFullPath(full, &bytes, &checksum) ||
        bytes != s_LoadedBlock.map.bytes || checksum != s_LoadedBlock.map.checksum)
    {
        LogLine("replay: skirmish map missing or changed");
        return false;
    }
    DWORD mapSize = ReadWholeFile(full, s_MapText, kMaxMapBytes);
    if (!mapSize) return false;
    static PatchItem items[512];
    DWORD count = Read32(s_LoadedPatch);
    if (count > 512) return false;
    DWORD pos = 4;
    for (DWORD i = 0; i < count; ++i)
    {
        DWORD kind = Read32(s_LoadedPatch + pos);
        DWORD len = Read32(s_LoadedPatch + pos + 4);
        pos += 8;
        items[i].kind = kind;
        items[i].len = len;
        items[i].data = s_LoadedPatch + pos;
        pos += len;
    }
    static TextSection secs[256];
    DWORD secCount = ParseSections(s_MapText, mapSize, secs, 256);
    if (!secCount) return false;
    DWORD outLen = (DWORD)(secs[0].start - s_MapText);
    if (outLen + 2 >= sizeof(s_OutputText)) return false;
    memcpy(s_OutputText, s_MapText, outLen);
    for (DWORD i = 0; i < secCount; ++i)
    {
        bool removed = false;
        for (DWORD k = 0; k < count && !removed; ++k)
        {
            if (items[k].kind == 1)
            {
                removed = SameName(secs[i].name, secs[i].nameLen, (const char*)items[k].data, items[k].len);
            }
            else
            {
                char bname[64];
                DWORD blen = 0;
                if (BlockName(items[k].data, items[k].len, bname, &blen))
                    removed = SameName(secs[i].name, secs[i].nameLen, bname, blen);
            }
        }
        if (removed) continue;
        if (outLen + secs[i].len + 2 > sizeof(s_OutputText)) return false;
        memcpy(s_OutputText + outLen, secs[i].start, secs[i].len);
        outLen += secs[i].len;
        if (outLen && s_OutputText[outLen - 1] != '\n') s_OutputText[outLen++] = '\n';
    }
    for (DWORD k = 0; k < count; ++k)
    {
        if (items[k].kind != 0) continue;
        if (outLen + items[k].len + 4 > sizeof(s_OutputText)) return false;
        if (outLen && s_OutputText[outLen - 1] != '\n') s_OutputText[outLen++] = '\n';
        memcpy(s_OutputText + outLen, items[k].data, items[k].len);
        outLen += items[k].len;
        s_OutputText[outLen++] = '\n';
    }
    const char* dir = GtGameDir();
    if (!dir || !*dir || lstrlenA(dir) + 1 + sizeof(kPlayScenarioName) + 1 > MAX_PATH) return false;
    wsprintfA(s_PlayScenario, "%s\\%s", dir, kPlayScenarioName);
    HANDLE file = CreateFileA(s_PlayScenario, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) { s_PlayScenario[0] = 0; return false; }
    DWORD written = 0;
    bool ok = WriteFile(file, s_OutputText, outLen, &written, NULL) && written == outLen;
    CloseHandle(file);
    if (!ok)
    {
        DeleteFileA(s_PlayScenario);
        s_PlayScenario[0] = 0;
        return false;
    }
    char log[96];
    wsprintfA(log, "replay: rebuilt skirmish scenario %u bytes", outLen);
    LogLine(log);
    return true;
}

static void DeletePlayScenario()
{
    if (s_PlayScenario[0])
    {
        DeleteFileA(s_PlayScenario);
        s_PlayScenario[0] = 0;
    }
}

static bool RestoreSkirmishStart()
{
    if (!s_LoadedSkirmish) return false;
    const auto* h = (const SkirmishSnapshotHeader*)s_LoadedSnapshot;
    if (h->configSize != kConfigBytes || h->houseCount < 1 || h->houseCount > kMaxHouses) return false;
    const BYTE* nodes = s_LoadedSnapshot + sizeof(SkirmishSnapshotHeader) + kConfigBytes;
    BYTE* vec = (BYTE*)ADDR_SESSION_NODES;
    using Calloc = void* (__cdecl *)(DWORD, DWORD);
    using Free = void (__cdecl *)(const void*);
    const auto free = (Free)ADDR_FREE;
    auto** items = (void**)((Calloc)ADDR_CALLOC)(h->houseCount, sizeof(void*));
    if (!items) return false;
    for (DWORD i = 0; i < h->houseCount; ++i)
    {
        BYTE* node = (BYTE*)((Calloc)ADDR_CALLOC)(1, kNodeBytes);
        if (!node)
        {
            for (DWORD j = 0; j < i; ++j) free(items[j]);
            free(items);
            return false;
        }
        memcpy(node, nodes + i * kNodeBytes, kNodeBytes);
        items[i] = node;
    }
    void** oldItems = *(void***)(vec + OFF_VECTOR_ITEMS);
    if (oldItems)
    {
        const DWORD oldCount = *(const DWORD*)(vec + OFF_VECTOR_COUNT);
        for (DWORD i = 0; i < oldCount; ++i) free(oldItems[i]);
        if (vec[OFF_VECTOR_ALLOC]) free(oldItems);
    }
    *(void***)(vec + OFF_VECTOR_ITEMS) = items;
    *(DWORD*)(vec + OFF_VECTOR_CAPACITY) = h->houseCount;
    vec[OFF_VECTOR_INIT] = 1;
    vec[OFF_VECTOR_ALLOC] = 1;
    *(DWORD*)(vec + OFF_VECTOR_COUNT) = h->houseCount;
    *(DWORD*)ADDR_SESSION_NODE_COUNT = h->houseCount;
    memcpy((void*)ADDR_SESSION_CONFIG, s_LoadedSnapshot + sizeof(SkirmishSnapshotHeader), kConfigBytes);
    *(DWORD*)ADDR_SESSION_COLOR = h->color;
    if (h->reserved == kResolvedSkirmish)
    {
        const auto* ext = (const SkirmishTopologyV2*)(nodes + h->houseCount * kNodeBytes);
        memcpy(Scenario() + OFF_SCEN_RANDOM, ext->scenarioRandom, SIZE_SCEN_RANDOM);
        memcpy((void*)ADDR_RANDOM_GLOBAL, ext->globalRandom, SIZE_SCEN_RANDOM);
    }
    else LogLine("replay: legacy skirmish snapshot lacks resolved AI slots");
    return true;
}

static void SkirmishAssignmentInputs()
{
    // CnCNet 已从 spawn.ini 覆盖 AI 槽位；此处真人的国家哨兵也已转成实际索引。
    BYTE* liveSlots = (BYTE*)(ADDR_SESSION_CONFIG + OFF_CONFIG_AI_SLOTS);
    const bool playing = s_PlayFrames != 0;
    if (playing ? !s_LoadedSkirmish : !s_SkirmishCaptured) return;
    if (!playing) s_SkirmishInputsCaptured = false;
    BYTE* snapshot = playing ? s_LoadedSnapshot : s_Snapshot;
    const auto* h = (const SkirmishSnapshotHeader*)snapshot;
    if (playing && h->reserved != kResolvedSkirmish) return;
    if (h->houseCount > kSkirmishSlots || h->houseCount != *(const DWORD*)(ADDR_SESSION_NODES + OFF_VECTOR_COUNT))
        return;
    auto** nodes = *(BYTE***)(ADDR_SESSION_NODES + OFF_VECTOR_ITEMS);
    if (!nodes) return;
    for (DWORD i = 0; i < h->houseCount; ++i)
        if (!nodes[i]) return;
    BYTE* config = snapshot + sizeof(*h);
    BYTE* savedNodes = config + kConfigBytes;
    if (playing)
        memcpy(liveSlots, config + OFF_CONFIG_AI_SLOTS, kAISlotsBytes);
    else
        memcpy(config + OFF_CONFIG_AI_SLOTS, liveSlots, kAISlotsBytes);
    for (DWORD i = 0; i < h->houseCount; ++i)
    {
        BYTE* saved = savedNodes + i * kNodeBytes;
        BYTE* dst = playing ? nodes[i] : saved;
        const BYTE* src = playing ? saved : nodes[i];
        memcpy(dst + OFF_NODE_COUNTRY, src + OFF_NODE_COUNTRY, sizeof(int));
        memcpy(dst + OFF_NODE_COLOR, src + OFF_NODE_COLOR, sizeof(int));
    }
    if (!playing) s_SkirmishInputsCaptured = true;
}

static void SkirmishStartingState(SkirmishDiplomacy& state, bool restore)
{
    auto** houses = *(BYTE***)ADDR_HOUSES_ITEMS;
    const DWORD count = *(const DWORD*)ADDR_HOUSES_COUNT;
    if (!houses || !count || count > 32 || (restore && count != state.houseCount)) return;
    if (!restore) state.houseCount = count;
    const DWORD slots = count < kSkirmishSlots ? count : kSkirmishSlots;
    for (DWORD i = 0; i < slots; ++i)
    {
        BYTE* house = houses[i];
        if (!house) continue;
        auto& start = *(int*)(house + OFF_HOUSE_STARTPOINT);
        auto& allies = *(DWORD*)(house + OFF_HOUSE_ALLIES);
        auto& startingAllies = *(DWORD*)(house + OFF_HOUSE_STARTALLIES);
        if (restore)
        {
            start = state.startPoints[i];
            allies = state.allies[i];
            startingAllies = state.startingAllies[i];
        }
        else
        {
            state.startPoints[i] = start;
            state.allies[i] = allies;
            state.startingAllies[i] = startingAllies;
        }
    }
}

static void CaptureSkirmishTopology()
{
    if (!s_SkirmishCaptured || !s_SkirmishInputsCaptured) return;
    auto* h = (SkirmishSnapshotHeader*)s_Snapshot;
    DWORD base = sizeof(SkirmishSnapshotHeader) + kConfigBytes + h->houseCount * kNodeBytes;
    if (h->houseCount > kSkirmishSlots) return;
    void** houses = *(void***)ADDR_HOUSES_ITEMS;
    DWORD count = *(const DWORD*)ADDR_HOUSES_COUNT;
    BYTE* scenario = Scenario();
    if (!houses || !scenario || count < 1 || count > 32) return;
    auto* ext = (SkirmishTopologyV2*)(s_Snapshot + base);
    memset(ext, 0, sizeof(*ext));
    auto& topology = ext->topology;
    topology.magic = kTopologyMagic;
    topology.houseCount = count;
    topology.version = 2;
    const DWORD slots = count < kSkirmishSlots ? count : kSkirmishSlots;
    for (DWORD i = 0; i < slots; ++i)
    {
        const BYTE* house = (const BYTE*)houses[i];
        if (!house) continue;
        topology.spawn[i] = *(const DWORD*)(house + OFF_HOUSE_BASESPAWN);
        topology.center[i] = *(const DWORD*)(house + OFF_HOUSE_BASECENTER);
    }
    SkirmishStartingState(ext->early, false);
    SkirmishStartingState(ext->late, false);
    memcpy(topology.houseIndices, scenario + OFF_SCEN_HOUSEINDICES, sizeof(topology.houseIndices));
    memcpy(ext->extraHouseIndices, scenario + OFF_SCEN_HOUSEINDICES + sizeof(topology.houseIndices),
           sizeof(ext->extraHouseIndices));
    memcpy(topology.homeCells, scenario + OFF_SCEN_HOMECELLS, sizeof(topology.homeCells));
    memcpy(topology.rng, scenario + OFF_SCEN_RANDOM, SIZE_SCEN_RANDOM);
    memcpy(ext->scenarioRandom, s_SkirmishScenarioRandom, SIZE_SCEN_RANDOM);
    memcpy(ext->globalRandom, s_SkirmishGlobalRandom, SIZE_SCEN_RANDOM);
    h->reserved = kResolvedSkirmish;
    s_SnapshotSize = base + sizeof(*ext);
}

// 回放时在 AssignHouses 返回后恢复同一批开局输出与随机器状态。
static void RestoreSkirmishTopology(bool early)
{
    if (!s_PlayFrames || !s_LoadedSkirmish) return;
    const auto* h = (const SkirmishSnapshotHeader*)s_LoadedSnapshot;
    DWORD base = sizeof(SkirmishSnapshotHeader) + kConfigBytes + h->houseCount * kNodeBytes;
    if (s_LoadedBlock.snapshotSize == base) return;
    auto* ext = (SkirmishTopology*)(s_LoadedSnapshot + base);
    const bool resolved = h->reserved == kResolvedSkirmish;
    auto* v2 = (SkirmishTopologyV2*)ext;
    if (early)
    {
        if (resolved) SkirmishStartingState(v2->early, true);
        return;
    }
    void** houses = *(void***)ADDR_HOUSES_ITEMS;
    DWORD count = *(const DWORD*)ADDR_HOUSES_COUNT;
    BYTE* scenario = Scenario();
    if (!houses || !scenario) return;
    if (resolved && count != ext->houseCount)
    {
        LogLine("replay: skirmish house count differs from recording");
        return;
    }
    const DWORD slots = count < kSkirmishSlots ? count : kSkirmishSlots;
    for (DWORD i = 0; i < slots && i < ext->houseCount; ++i)
    {
        BYTE* house = (BYTE*)houses[i];
        if (!house) continue;
        *(DWORD*)(house + OFF_HOUSE_BASESPAWN) = ext->spawn[i];
        *(DWORD*)(house + OFF_HOUSE_BASECENTER) = ext->center[i];
    }
    memcpy(scenario + OFF_SCEN_HOUSEINDICES, ext->houseIndices, sizeof(ext->houseIndices));
    if (resolved)
    {
        SkirmishStartingState(v2->late, true);
        memcpy(scenario + OFF_SCEN_HOUSEINDICES + sizeof(ext->houseIndices),
               v2->extraHouseIndices, sizeof(v2->extraHouseIndices));
    }
    memcpy(scenario + OFF_SCEN_HOMECELLS, ext->homeCells, sizeof(ext->homeCells));
    memcpy(scenario + OFF_SCEN_RANDOM, ext->rng, SIZE_SCEN_RANDOM);
    char log[160];
    wsprintfA(log, "replay: skirmish topology restored houses=%u/%u spawn0=%u center0=%u idx0=%d",
              count, ext->houseCount, ext->spawn[0], ext->center[0], (int)ext->houseIndices[0]);
    LogLine(log);
}

static void SetPlayScenarioName()
{
    BYTE* scenario = Scenario();
    if (!scenario) return;
    lstrcpynA((char*)(scenario + OFF_SCEN_FILE), kPlayScenarioName, 0x104);
    lstrcpynA((char*)ADDR_SESSION_SCENARIO, kPlayScenarioName, 0x202);
}

static bool ReplayWorldEvent(BYTE type)
{
    return (type >= 1 && type <= 24) || type == 30 || type == 0x22 ||
           (type >= 42 && type <= 46);
}

static void SuppressPlaybackInput()
{
    volatile int* queue = (volatile int*)ADDR_OUT_COUNT;
    const int count = queue[0];
    const int head = queue[1];
    if (count <= 0 || count > (int)EVT_CAP || head < 0 || head >= (int)EVT_CAP)
        return;
    int kept = 0;
    BYTE* events = (BYTE*)(ADDR_OUT_COUNT + 12u);
    volatile int* timings = (volatile int*)ADDR_OUT_PAR;
    for (int offset = 0; offset < count; ++offset)
    {
        const int read = (head + offset) & (EVT_CAP - 1);
        BYTE* event = events + read * EVT_SIZE;
        if (ReplayWorldEvent(event[0])) continue;
        const int write = (head + kept) & (EVT_CAP - 1);
        if (write != read)
        {
            for (unsigned j = 0; j < EVT_SIZE; ++j)
                events[write * EVT_SIZE + j] = event[j];
            timings[write] = timings[read];
        }
        ++kept;
    }
    queue[0] = kept;
    queue[2] = (head + kept) & (EVT_CAP - 1);
}

static void LogSkirmishCountries(const char* phase)
{
    auto** houses = *(const BYTE***)ADDR_HOUSES_ITEMS;
    auto** types = *(const BYTE***)ADDR_COUNTRY_TYPES;
    const int typeCount = *(const int*)ADDR_COUNTRY_TYPES_COUNT;
    const DWORD count = *(const DWORD*)ADDR_HOUSES_COUNT;
    const BYTE* player = *(const BYTE**)ADDR_CURPLAYER;
    if (!houses || !types) return;
    for (DWORD slot = 0; slot < count && slot < kSkirmishSlots; ++slot)
    {
        const BYTE* house = houses[slot];
        if (!house) continue;
        const auto* type = *(const BYTE* const*)(house + OFF_HOUSE_TYPE);
        int country = 0;
        while (type && country < typeCount && types[country] != type) ++country;
        char log[128];
        wsprintfA(log, "replay: skirmish %s slot=%u local=%u country=%d color=%d start=%d",
                  phase, slot, (unsigned)(house == player), type && country < typeCount ? country : -1,
                  *(const int*)(house + OFF_HOUSE_COLORSCHEME), *(const int*)(house + OFF_HOUSE_STARTPOINT));
        LogLine(log);
    }
}

// 分块 LZ4 式压缩：128KB 一块，4 字节最小匹配、16 位回退窗口。
// 逐帧流有大量零填充和重复事件，随机字节也能稳定压到原来的 1/8 以下。
static DWORD CompressBlock(const BYTE* src, DWORD size, BYTE* dst, DWORD cap)
{
    memset(s_PackTable, 0, sizeof(s_PackTable));
    DWORD op = 0, anchor = 0, ip = 0;
    while (ip + 4 <= size)
    {
        DWORD hash = (Read32(src + ip) * 2654435761u) >> 17;
        DWORD ref = s_PackTable[hash] ? s_PackTable[hash] - 1 : 0xffffffffu;
        s_PackTable[hash] = ip + 1;
        if (ref == 0xffffffffu || ip - ref > 65535u || ip == ref ||
            Read32(src + ref) != Read32(src + ip))
        {
            ++ip;
            continue;
        }
        DWORD len = 4;
        while (ip + len < size && src[ref + len] == src[ip + len]) ++len;
        DWORD lit = ip - anchor;
        DWORD extraLit = lit >= 15 ? (lit - 15) / 255 + 1 : 0;
        DWORD extraMatch = len - 4 >= 15 ? (len - 4 - 15) / 255 + 1 : 0;
        if (op + 1 + extraLit + lit + 2 + extraMatch > cap) return 0;
        DWORD tokenPos = op++;
        BYTE token = (BYTE)((lit >= 15 ? 15 : lit) << 4);
        if (lit >= 15)
        {
            DWORD rem = lit - 15;
            while (rem >= 255) { dst[op++] = 255; rem -= 255; }
            dst[op++] = (BYTE)rem;
        }
        if (lit) { memcpy(dst + op, src + anchor, lit); op += lit; }
        DWORD offset = ip - ref;
        dst[op++] = (BYTE)offset;
        dst[op++] = (BYTE)(offset >> 8);
        DWORD match = len - 4;
        token |= (BYTE)(match >= 15 ? 15 : match);
        if (match >= 15)
        {
            DWORD rem = match - 15;
            while (rem >= 255) { dst[op++] = 255; rem -= 255; }
            dst[op++] = (BYTE)rem;
        }
        dst[tokenPos] = token;
        ip += len;
        anchor = ip;
    }
    DWORD lit = size - anchor;
    if (lit)
    {
        DWORD extraLit = lit >= 15 ? (lit - 15) / 255 + 1 : 0;
        if (op + 1 + extraLit + lit > cap) return 0;
        dst[op++] = (BYTE)((lit >= 15 ? 15 : lit) << 4);
        if (lit >= 15)
        {
            DWORD rem = lit - 15;
            while (rem >= 255) { dst[op++] = 255; rem -= 255; }
            dst[op++] = (BYTE)rem;
        }
        memcpy(dst + op, src + anchor, lit);
        op += lit;
    }
    return op;
}

static bool DecompressBlock(const BYTE* src, DWORD compSize, BYTE* dst, DWORD rawSize)
{
    DWORD ip = 0, op = 0;
    while (op < rawSize)
    {
        if (ip >= compSize) return false;
        BYTE token = src[ip++];
        DWORD lit = token >> 4;
        if (lit == 15)
        {
            BYTE b;
            do
            {
                if (ip >= compSize) return false;
                b = src[ip++];
                lit += b;
            } while (b == 255);
        }
        if (lit > rawSize - op || lit > compSize - ip) return false;
        if (lit) { memcpy(dst + op, src + ip, lit); op += lit; ip += lit; }
        if (op == rawSize) break;
        if (ip + 2 > compSize) return false;
        DWORD offset = src[ip] | ((DWORD)src[ip + 1] << 8);
        ip += 2;
        if (!offset || offset > op) return false;
        DWORD match = token & 15;
        if (match == 15)
        {
            BYTE b;
            do
            {
                if (ip >= compSize) return false;
                b = src[ip++];
                match += b;
            } while (b == 255);
        }
        match += 4;
        if (match > rawSize - op) return false;
        for (DWORD i = 0; i < match; ++i)
        {
            dst[op] = dst[op - offset];
            ++op;
        }
    }
    return op == rawSize && ip == compSize;
}

static bool EngineHeaderValid(const BYTE* bytes, bool campaign)
{
    unsigned name = 12;
    while (name < 12 + 260 && bytes[name])
    {
        if (campaign && (bytes[name] == '\\' || bytes[name] == '/' || bytes[name] == ':')) return false;
        ++name;
    }
    return name >= 12 + 4 && name < 12 + 260 && bytes[name] == 0;
}

// 每帧都含事件数；录像帧决定注入边界，EventClass::Frame 保留原调度帧。
static bool ValidateChunkFrames(const BYTE* data, DWORD size, DWORD expectedFrames, bool startsRecording)
{
    DWORD pos = startsRecording ? kInitialRandomBytes : 0, count = 0;
    while (pos < size)
    {
        if (size - pos < kMinFrameBytes) return false;
        const DWORD markers = Read32(data + pos);
        if (markers > kMaxClickMarkers || markers * sizeof(ClickMarker) > size - pos - kMinFrameBytes)
            return false;
        pos += sizeof(DWORD) + markers * sizeof(ClickMarker);
        DWORD selected = Read32(data + pos + 12);
        if (selected > 4096 || selected * 4u > size - pos - (kMinFrameBytes - sizeof(DWORD))) return false;
        pos += sizeof(DWORD) + kFrameHeaderBytes + selected * 4;
        DWORD events = Read32(data + pos);
        pos += 4;
        if (events > DO_CAP || events * EVT_SIZE > size - pos - kFrameChecksumsBytes) return false;
        pos += events * EVT_SIZE + kFrameChecksumsBytes;
        ++count;
        if (count > expectedFrames) return false;
    }
    return pos == size && count == expectedFrames;
}

static bool ParseContainer(const wchar_t* path, ReplayInfo* info, const char* rawOut, bool loadSkirmish)
{
    if (info) memset(info, 0, sizeof(*info));
    if (loadSkirmish) s_LoadedSkirmish = false;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file, &length) || length.QuadPart < (LONGLONG)(sizeof(ContainerHeader) + kHeaderBytes) ||
        length.QuadPart > 0x7fffffffLL)
    {
        CloseHandle(file);
        return false;
    }
    ContainerHeader header;
    DWORD got = 0;
    if (!ReadFile(file, &header, sizeof(header), &got, NULL) || got != sizeof(header) ||
        header.magic != kContainerMagic || header.version != kContainerVersion ||
        header.engineHeaderSize != kHeaderBytes || header.flags ||
        header.extraSize > kMaxBlock ||
        (ULONGLONG)sizeof(ContainerHeader) + kHeaderBytes + header.extraSize > (ULONGLONG)length.QuadPart)
    {
        CloseHandle(file);
        return false;
    }
    BYTE engineHeader[kHeaderBytes];
    if (!ReadFile(file, engineHeader, sizeof(engineHeader), &got, NULL) || got != sizeof(engineHeader) ||
        (header.extraSize && (!ReadFile(file, s_ReadExtra, header.extraSize, &got, NULL) || got != header.extraSize)))
    {
        CloseHandle(file);
        return false;
    }
    DWORD hash = HashBytes(2166136261u, (const BYTE*)&header, sizeof(ContainerHeader) - sizeof(DWORD));
    hash = HashBytes(hash, engineHeader, kHeaderBytes);
    hash = HashBytes(hash, s_ReadExtra, header.extraSize);
    if (hash != header.checksum)
    {
        CloseHandle(file);
        return false;
    }
    bool validKind = header.kind == kMagic || header.kind == kCaptureMagic ||
                     header.kind == kSaveMagic || header.kind == kSkirmishMagic;
    bool campaign = header.kind == kMagic;
    if (!validKind || !EngineHeaderValid(engineHeader, campaign))
    {
        CloseHandle(file);
        return false;
    }
    Footer footer = { header.kind, header.campaign,
                      { header.difficulty0, header.difficulty1 }, header.special, 0 };
    SaveReference save = {};
    SaveReference map = {};
    if (header.kind == kMagic)
    {
        if (footer.campaign < 0 || footer.campaign >= *(int*)ADDR_REPLAY_CAMPAIGN_COUNT ||
            footer.difficulty[0] > 2 || footer.difficulty[1] > 2 || header.extraSize)
        {
            CloseHandle(file);
            return false;
        }
    }
    else if (header.kind == kSaveMagic)
    {
        if ((footer.campaign != 0 && footer.campaign != 5) || header.extraSize != sizeof(SaveReference))
        {
            CloseHandle(file);
            return false;
        }
        memcpy(&save, s_ReadExtra, sizeof(save));
        if (!save.bytes || !SavePathValid(save.path))
        {
            CloseHandle(file);
            return false;
        }
    }
    else if (header.kind == kSkirmishMagic)
    {
        if (header.extraSize < sizeof(SkirmishBlock))
        {
            CloseHandle(file);
            return false;
        }
        SkirmishBlock block;
        memcpy(&block, s_ReadExtra, sizeof(block));
        if (!MapPathValid(block.map.path) || !block.map.bytes || !block.map.checksum ||
            block.snapshotSize > kSnapshotCap || block.patchSize > kPatchCap ||
            sizeof(SkirmishBlock) + block.snapshotSize + block.patchSize != header.extraSize)
        {
            CloseHandle(file);
            return false;
        }
        const BYTE* snap = s_ReadExtra + sizeof(SkirmishBlock);
        const BYTE* patch = snap + block.snapshotSize;
        if (!ValidateSnapshot(snap, block.snapshotSize) || !ValidatePatch(patch, block.patchSize) ||
            (loadSkirmish && !LoadSkirmishBlock(s_ReadExtra, header.extraSize)))
        {
            CloseHandle(file);
            return false;
        }
        map = block.map;
    }
    else if (header.extraSize)
    {
        CloseHandle(file);
        return false;
    }

    HANDLE out = INVALID_HANDLE_VALUE;
    if (rawOut)
    {
        out = CreateFileA(rawOut, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (out == INVALID_HANDLE_VALUE)
        {
            CloseHandle(file);
            return false;
        }
        if (!WriteFile(out, engineHeader, kHeaderBytes, &got, NULL) || got != kHeaderBytes)
        {
            CloseHandle(out);
            CloseHandle(file);
            DeleteFileA(rawOut);
            return false;
        }
    }
    DWORD frames = 0;
    bool writeFailed = false;
    for (;;)
    {
        ChunkHeader chunk;
        if (!ReadFile(file, &chunk, sizeof(chunk), &got, NULL) || got != sizeof(chunk)) break;
        if (chunk.magic != kChunkMagic || chunk.rawSize == 0 || chunk.rawSize > kChunkMaxRaw ||
            chunk.compSize < 2 || chunk.compSize > kChunkMaxComp || chunk.frames == 0 ||
            chunk.frames > chunk.rawSize / kMinFrameBytes || chunk.frameBase != frames) break;
        if (!ReadFile(file, s_PackOut, chunk.compSize, &got, NULL) || got != chunk.compSize) break;
        if (!DecompressBlock(s_PackOut, chunk.compSize, s_ReadRaw, chunk.rawSize)) break;
        if (HashBytes(2166136261u, s_ReadRaw, chunk.rawSize) != chunk.checksum) break;
        if (!ValidateChunkFrames(s_ReadRaw, chunk.rawSize, chunk.frames, frames == 0)) break;
        if (out != INVALID_HANDLE_VALUE &&
            (!WriteFile(out, s_ReadRaw, chunk.rawSize, &got, NULL) || got != chunk.rawSize))
        {
            writeFailed = true;
            break;
        }
        frames += chunk.frames;
    }
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    CloseHandle(file);
    if (writeFailed || frames == 0)
    {
        if (rawOut) DeleteFileA(rawOut);
        return false;
    }
    if (info)
    {
        info->footer = footer;
        info->save = save;
        info->map = map;
        info->frames = frames;
        info->hasSave = header.kind == kSaveMagic;
        info->hasSkirmish = header.kind == kSkirmishMagic;
    }
    return true;
}

static bool SetEngineFile(const char* path)
{
    using SetName = const char* (__attribute__((thiscall)) *)(void*, const char*);
    const char* name = ((SetName)ADDR_REPLAY_SET_NAME)((void*)ADDR_REPLAY_FILE, path);
    return name && !lstrcmpiA(name, path);
}

static bool StageReplay(const wchar_t* source, char* path, ReplayInfo* info)
{
    // 原生 CCFile 只支持 ANSI 路径；把分段压缩流还原成 464 字节头的原生帧流临时副本。
    char dir[MAX_PATH];
    if (!Path(dir, "") || !GetTempFileNameA(dir, "PLY", 0, path)) return false;
    if (!ParseContainer(source, info, path, true))
    {
        DeleteFileA(path);
        path[0] = 0;
        return false;
    }
    return true;
}

static void CloseEngineFile()
{
    using Close = void (__attribute__((thiscall)) *)(void*);
    ((Close)ADDR_REPLAY_CLOSE)((void*)ADDR_REPLAY_FILE);
}

static void DurationText(wchar_t* out, ULONGLONG elapsed)
{
    unsigned total = (unsigned)(elapsed / 1000);
    unsigned h = total / 3600, m = (total / 60) % 60, s = total % 60;
    if (Lang_IsChinese())
    {
        if (h) wsprintfW(out, L"%u时%02u分%02u秒", h, m, s);
        else if (m) wsprintfW(out, L"%u分%02u秒", m, s);
        else wsprintfW(out, L"%u秒", s);
    }
    else
    {
        if (h) wsprintfW(out, L"%uh%02um%02us", h, m, s);
        else if (m) wsprintfW(out, L"%um%02us", m, s);
        else wsprintfW(out, L"%us", s);
    }
}

static bool FlushChunk()
{
    if (!s_File || !s_ChunkBytes) return true;
    DWORD packed = CompressBlock(s_ChunkRaw, s_ChunkBytes, s_PackOut, kChunkMaxComp);
    if (!packed) return false;
    ChunkHeader header = { kChunkMagic, s_ChunkBytes, packed, s_ChunkFrames,
                           s_FlushedFrames, HashBytes(2166136261u, s_ChunkRaw, s_ChunkBytes) };
    DWORD written = 0;
    if (!WriteFile(s_File, &header, sizeof(header), &written, NULL) || written != sizeof(header)) return false;
    if (!WriteFile(s_File, s_PackOut, packed, &written, NULL) || written != packed) return false;
    s_FlushedFrames += s_ChunkFrames;
    s_ChunkBytes = 0;
    s_ChunkFrames = 0;
    return true;
}

static bool AppendFrame(const BYTE* bytes, DWORD size)
{
    if (!s_File || !size || size > kChunkMaxRaw) return false;
    if (s_ChunkBytes && (s_ChunkBytes + size > kChunkTarget || s_ChunkBytes + size > kChunkMaxRaw))
        if (!FlushChunk()) return false;
    memcpy(s_ChunkRaw + s_ChunkBytes, bytes, size);
    s_ChunkBytes += size;
    ++s_ChunkFrames;
    return true;
}

static void FailRecordingWrite()
{
    if (s_File)
    {
        CloseHandle(s_File);
        s_File = NULL;
    }
    s_ChunkBytes = s_ChunkFrames = s_FlushedFrames = s_RecordFrames = 0;
    s_FrameBytes = 0;
    // 已刷出的分段仍在原 .mor 名下，作为部分记录保留。
    s_Recording[0] = 0;
    LogLine("replay: frame write failed; kept partial recording");
}

static void FinishRecording()
{
    s_Attempted = false;
    s_FrameBytes = 0;
    const ULONGLONG elapsed = s_Recording[0] ? GetTickCount64() - s_RecordStarted : 0;
    const bool keep = s_Recording[0] && elapsed >= (ULONGLONG)Replay_MinSeconds() * 1000 && s_RecordFrames > 0;
    bool flushed = true;
    if (s_File)
    {
        if (keep && s_ChunkBytes) flushed = FlushChunk();
        CloseHandle(s_File);
        s_File = NULL;
    }
    s_ChunkBytes = s_ChunkFrames = s_FlushedFrames = s_RecordFrames = 0;
    if (!s_Recording[0]) return;
    if (!keep)
    {
        DeleteFileW(s_Recording);
        s_Recording[0] = 0;
        LogLine("replay: discarded short recording");
        return;
    }
    if (!flushed)
    {
        s_Recording[0] = 0;
        LogLine("replay: final chunk write failed; kept partial recording");
        return;
    }
    SYSTEMTIME now;
    wchar_t name[REPLAY_NAME_CAP], path[MAX_PATH];
    GetLocalTime(&now);
    wchar_t duration[32], label[160];
    DurationText(duration, elapsed);
    wsprintfW(label, L"%s %02u-%02u %02u-%02u-%02u %s",
              s_Title, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, duration);
    bool renamed = false;
    for (unsigned i = 1; i <= 99; ++i)
    {
        if (i == 1) wsprintfW(name, L"%s.mor", label);
        else wsprintfW(name, L"%s (%u).mor", label, i);
        if (!WidePath(path, name)) break;
        if (MoveFileW(s_Recording, path))
        {
            renamed = true;
            break;
        }
        DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) break;
    }
    LogLine(renamed ? "replay: recording saved" : "replay: final rename failed; kept partial recording");
    s_Recording[0] = 0;
}

static void StartRecording(DWORD frame)
{
    s_Attempted = true;
    const BYTE* scenario = Scenario();
    if (!scenario)
    {
        LogLine("replay: recording has no scenario");
        return;
    }
    int mode = *(int*)ADDR_GAMEMODE;
    int campaign = *(const int*)(scenario + 0x34CC);
    const BYTE* name = scenario + 0x125C;
    const DWORD difficulty = ((const DWORD*)ADDR_REPLAY_OPTIONS)[1];
    bool native = mode == 0 && !s_FromSave && !frame && difficulty <= 2 &&
                  campaign >= 0 && campaign < *(int*)ADDR_REPLAY_CAMPAIGN_COUNT;
    bool saved = Offline() && s_FromSave && s_LoadedSave.bytes && frame == s_LoadedFrame;
    bool skirmish = mode == 5 && !s_FromSave && !frame && s_SkirmishCaptured && s_SnapshotSize;
    s_RecordingSave = s_LoadedSave;
    lstrcpynA(s_SkirmishScenario, (const char*)(scenario + OFF_SCEN_FILE), sizeof(s_SkirmishScenario));
    const BYTE* extra = NULL;
    DWORD extraSize = 0;
    if (skirmish)
    {
        DWORD blockSize = BuildSkirmishBlock();
        if (blockSize)
        {
            extra = s_PendingBlock;
            extraSize = blockSize;
            LogSkirmishCountries("record");
        }
        else
        {
            LogLine("replay: skirmish block unavailable; archiving capture");
            skirmish = false;
        }
    }
    DWORD kind = native ? kMagic : saved ? kSaveMagic : skirmish ? kSkirmishMagic : kCaptureMagic;
    if (kind == kSaveMagic)
    {
        extra = (const BYTE*)&s_RecordingSave;
        extraSize = sizeof(s_RecordingSave);
    }
    s_Metadata = { kind, native ? campaign : mode,
                   { native ? difficulty : frame, native ? 2u - difficulty : 0u }, s_InitialSpecial, 0 };

    DWORD* header = (DWORD*)s_Data;
    header[0] = *(DWORD*)ADDR_REPLAY_BUILD_LEVEL;
    header[1] = skirmish ? s_SkirmishSeed : *(DWORD*)ADDR_REPLAY_SEED;
    header[2] = *(const DWORD*)(scenario + 0x1254);
    for (unsigned i = 0; i < 260; ++i) s_Data[12 + i] = name[i];
    header[68] = *(DWORD*)ADDR_REPLAY_CUSTOM_SEED;
    header[69] = s_InitialSpecial;
    // 播放时仅使用难度，不将本机网络/界面设置写入录像。
    for (unsigned i = 70; i < kHeaderBytes / 4; ++i) header[i] = 0;
    header[71] = difficulty;
    header[72] = ((const DWORD*)ADDR_REPLAY_OPTIONS)[2];

    ReplayTitle(scenario);
    wchar_t dirW[MAX_PATH];
    if (!WidePath(dirW, L""))
    {
        LogLine("replay: cannot create recording path");
        return;
    }
    int dirLen = lstrlenW(dirW);
    while (dirLen > 3 && (dirW[dirLen - 1] == L'\\' || dirW[dirLen - 1] == L'/')) dirW[--dirLen] = 0;
    CreateDirectoryW(dirW, NULL);

    // 直接从最终的 .mor 文件名开始写：异常退出后这个前缀文件仍可按部分记录使用。
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t base[160], candidate[REPLAY_NAME_CAP], path[MAX_PATH];
    wsprintfW(base, L"%s %02u-%02u %02u-%02u-%02u",
              s_Title, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    HANDLE file = INVALID_HANDLE_VALUE;
    for (unsigned i = 1; i <= 99; ++i)
    {
        if (i == 1) wsprintfW(candidate, L"%s.mor", base);
        else wsprintfW(candidate, L"%s (%u).mor", base, i);
        if (!WidePath(path, candidate)) break;
        file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE)
        {
            lstrcpyW(s_Recording, path);
            break;
        }
        DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) break;
    }
    if (file == INVALID_HANDLE_VALUE)
    {
        LogLine("replay: cannot create recording path");
        return;
    }

    ContainerHeader ch = {};
    ch.magic = kContainerMagic;
    ch.version = kContainerVersion;
    ch.kind = s_Metadata.magic;
    ch.campaign = s_Metadata.campaign;
    ch.difficulty0 = s_Metadata.difficulty[0];
    ch.difficulty1 = s_Metadata.difficulty[1];
    ch.special = s_Metadata.special;
    ch.extraSize = extraSize;
    ch.engineHeaderSize = kHeaderBytes;
    DWORD hash = HashBytes(2166136261u, (const BYTE*)&ch, sizeof(ContainerHeader) - sizeof(DWORD));
    hash = HashBytes(hash, (const BYTE*)s_Data, kHeaderBytes);
    if (extraSize) hash = HashBytes(hash, extra, extraSize);
    ch.checksum = hash;

    DWORD written = 0;
    bool ok = WriteFile(file, &ch, sizeof(ch), &written, NULL) && written == sizeof(ch) &&
              WriteFile(file, s_Data, kHeaderBytes, &written, NULL) && written == kHeaderBytes &&
              (!extraSize || (WriteFile(file, extra, extraSize, &written, NULL) && written == extraSize));
    if (!ok)
    {
        CloseHandle(file);
        DeleteFileW(s_Recording);
        s_Recording[0] = 0;
        LogLine("replay: cannot write recording header");
        return;
    }
    s_File = file;
    s_RecordStarted = GetTickCount64();
    s_NextFrame = frame;
    s_WrittenBytes = 0;
    s_RecordFrames = 0;
    s_FlushedFrames = 0;
    s_ChunkBytes = 0;
    s_ChunkFrames = 0;
    char log[128];
    wsprintfA(log, "replay: recording started mode=%d frame=%u campaign=%d kind=%u",
              mode, frame, campaign, kind);
    LogLine(log);
}

static void EndPlayback()
{
    if (!s_PlayFrames) return;
    EndCameraDrag();
    RestoreObserverPanel();
    for (unsigned i = 0; i < sizeof(s_OldOptions) / sizeof(s_OldOptions[0]); ++i)
        ((unsigned*)ADDR_REPLAY_OPTIONS)[i] = s_OldOptions[i];
    *(unsigned*)ADDR_REPLAY_SPECIAL = s_OldSpecial;
    *(unsigned*)ADDR_REPLAY_BUILD_LEVEL = s_OldBuildLevel;
    SetEngineFile("RECORD.BIN");
    s_PlayFrames = 0;
    DeleteFileA(s_PlayPath);
    s_PlayPath[0] = 0;
    DeletePlayScenario();
    s_LoadedSkirmish = false;
    s_ViewKeyDown = s_Dragging = s_ViewerCamera = s_ViewRedraw = s_DrawGlobal = false;
    s_TabLbDown = false;
    s_EscWasDown = false;
    s_ObserverObject = NULL;
    LogLine("replay: playback finished");
}
}

bool Replay_AutoRecord()
{
    if (s_AutoRecord < 0) s_AutoRecord = GetPrivateProfileIntA("Replay", "AutoRecord", 1, g_IniPath) != 0;
    return s_AutoRecord != 0;
}

void Replay_SetAutoRecord(bool enabled)
{
    s_AutoRecord = enabled;
    if (!enabled)
        FinishRecording();
}

int Replay_MinSeconds()
{
    if (s_MinSeconds < 0)
    {
        int seconds = (int)GetPrivateProfileIntA("Replay", "MinSeconds", kDefaultMinSeconds, g_IniPath);
        Replay_SetMinSeconds(seconds < 0 ? kDefaultMinSeconds : seconds);
    }
    return s_MinSeconds;
}

void Replay_SetMinSeconds(int seconds)
{
    s_MinSeconds = seconds < 0 ? 0 : seconds > 3600 ? 3600 : seconds;
}

bool Replay_GlobalView()
{
    if (s_GlobalView < 0) s_GlobalView = GetPrivateProfileIntA("Replay", "GlobalView", 0, g_IniPath) != 0;
    return s_GlobalView != 0;
}

void Replay_SetGlobalView(bool enabled)
{
    s_GlobalView = enabled;
    s_ViewRedraw = true;
    EndCameraDrag();
    s_ViewerCamera = false;
    s_ObserverObject = NULL;
    s_ObserverLeftDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    s_ObserverRightDown = s_ObserverPanelDrag = false;
    if (!enabled) RestoreObserverPanel();
    if (s_PlayFrames)
    {
        // 切视角: 侧栏整栏、页签底图与雷达重新绘制; 下一帧渲染走整幅重画。
        *(volatile unsigned char*)ADDR_SB_NEEDBG = 1;
        *(volatile unsigned char*)ADDR_SB_REDRAW = 1;
        *(volatile unsigned char*)ADDR_SB_REDRAW2 = 1;
        *(volatile unsigned char*)ADDR_SB_NEEDRD = 1;
        *(volatile unsigned char*)ADDR_FULLREDRAW = 1;
    }
}

static unsigned char ClassifyReplay(const wchar_t* path)
{
    ReplayInfo info;
    if (!ParseContainer(path, &info, NULL, false)) return REPLAY_STATE_INVALID;
    // 归档捕获没有可用的起点数据，不是损坏文件。
    if (info.footer.magic == kCaptureMagic) return REPLAY_STATE_ARCHIVED;
    if (info.footer.magic == kSaveMagic && !SaveMatches(info.save)) return REPLAY_STATE_SAVE_UNAVAILABLE;
    if (info.footer.magic == kSkirmishMagic)
    {
        char full[MAX_PATH];
        DWORD bytes = 0, checksum = 0;
        if (!ResolveGameFile(info.map.path, full) || !FingerprintFullPath(full, &bytes, &checksum) ||
            bytes != info.map.bytes || checksum != info.map.checksum)
            return REPLAY_STATE_MAP_UNAVAILABLE;
    }
    return REPLAY_STATE_OK;
}

int Replay_List(wchar_t (*names)[REPLAY_NAME_CAP], unsigned char* states)
{
    wchar_t path[MAX_PATH];
    if (!WidePath(path, L"*.mor")) return 0;
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(path, &entry);
    if (find == INVALID_HANDLE_VALUE) return 0;
    FILETIME times[REPLAY_LIST_CAP];
    int count = 0;
    do
    {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !IsName(entry.cFileName)) continue;
        if (s_Recording[0])
        {
            wchar_t full[MAX_PATH];
            if (WidePath(full, entry.cFileName) && !lstrcmpiW(full, s_Recording)) continue;
        }
        int index = 0;
        while (index < count && (CompareFileTime(&times[index], &entry.ftLastWriteTime) > 0 ||
               (CompareFileTime(&times[index], &entry.ftLastWriteTime) == 0 &&
                lstrcmpiW(names[index], entry.cFileName) > 0))) ++index;
        if (index == REPLAY_LIST_CAP) continue;
        if (count < REPLAY_LIST_CAP) ++count;
        for (int i = count - 1; i > index; --i)
        {
            times[i] = times[i - 1];
            lstrcpyW(names[i], names[i - 1]);
        }
        times[index] = entry.ftLastWriteTime;
        lstrcpyW(names[index], entry.cFileName);
    } while (FindNextFileW(find, &entry));
    FindClose(find);
    if (states)
        for (int i = 0; i < count; ++i)
        {
            wchar_t full[MAX_PATH];
            states[i] = WidePath(full, names[i]) ? ClassifyReplay(full) : REPLAY_STATE_INVALID;
        }
    return count;
}

bool Replay_CanPlay()
{
    return Offline() && *(BYTE*)ADDR_SCEN_STARTED && !(Flags() & kPlay) && !s_Requested[0];
}

bool Replay_Delete(const wchar_t* name)
{
    wchar_t path[MAX_PATH];
    if (!IsName(name) || !WidePath(path, name)) return false;
    if (s_Recording[0] && !lstrcmpiW(path, s_Recording)) return false;
    return DeleteFileW(path) != 0;
}

bool Replay_Request(const wchar_t* name)
{
    s_SaveUnavailable = false;
    s_MapUnavailable = false;
    ReplayInfo info;
    wchar_t path[MAX_PATH];
    if (!Replay_CanPlay() || !IsName(name) || !WidePath(path, name) || !StageReplay(path, s_Requested, &info))
        return false;
    if (info.footer.magic == kSaveMagic) s_SaveUnavailable = !SaveMatches(info.save);
    if (info.footer.magic == kSkirmishMagic)
    {
        DeletePlayScenario();
        if (!BuildSkirmishScenario())
        {
            s_MapUnavailable = true;
            LogLine("replay: skirmish map unavailable");
        }
    }
    bool ready = info.footer.magic != kCaptureMagic && !s_SaveUnavailable && !s_MapUnavailable;
    // 与原版「中止任务」共用 Queue_Exit，走标准 EXIT 事件。
    using QueueExit = bool (__attribute__((cdecl)) *)();
    if (ready && ((QueueExit)ADDR_REPLAY_QUEUE_EXIT)())
    {
        s_Metadata = info.footer;
        s_RequestedSave = info.save;
        s_RequestedFrames = info.frames;
        LogLine("replay: playback requested");
        return true;
    }
    DeletePlayScenario();
    DeleteFileA(s_Requested);
    s_Requested[0] = 0;
    return false;
}

bool Replay_SaveUnavailable() { return s_SaveUnavailable; }
bool Replay_MapUnavailable() { return s_MapUnavailable; }

void Replay_OnLoad(const char* path)
{
    if (s_LoadingPlayback) return;
    FinishRecording();
    s_FromSave = true;
    s_LoadedSave = {};
    s_LoadedFrame = *(DWORD*)ADDR_FRAME;
    if (s_Requested[0]) DeleteFileA(s_Requested);
    s_Requested[0] = 0;
    if (!Offline() || !path || !SavePathValid(path)) return;
    // 成功出口的路径与 Load_Game 实际打开的文件一致。
    lstrcpyA(s_LoadedSave.path, path);
    FingerprintSave(path, &s_LoadedSave.bytes, &s_LoadedSave.checksum);
}

#define REPLAY_HOOK(name) extern "C" __declspec(dllexport) DWORD __cdecl name(void* regs)

// Select_Game: 原生录像读取判定，进入时上一局已经完成清理。
REPLAY_HOOK(Replay_SelectGame)
{
    if (!s_Requested[0]) return 0;
    bool ready = Offline() && !Flags() && s_RequestedFrames > 0 &&
                 GetFileAttributesA(s_Requested) != INVALID_FILE_ATTRIBUTES;
    if (ready && s_Metadata.magic == kSkirmishMagic && (!s_LoadedSkirmish || !s_PlayScenario[0]))
        ready = false;
    if (ready && SetEngineFile(s_Requested))
    {
        // ESI 是回到主菜单的 selection。
        *(DWORD*)((char*)regs + REG_OFF_ESI) = 0x12;
        for (unsigned i = 0; i < sizeof(s_OldOptions) / sizeof(s_OldOptions[0]); ++i)
            s_OldOptions[i] = ((unsigned*)ADDR_REPLAY_OPTIONS)[i];
        s_OldSpecial = *(unsigned*)ADDR_REPLAY_SPECIAL;
        s_OldBuildLevel = *(unsigned*)ADDR_REPLAY_BUILD_LEVEL;
        s_PlayFrames = s_RequestedFrames;
        s_CheckpointMismatches = 0;
        s_ReplacedSourceLogged = false;
        s_EventMismatchLogged = false;
        s_PlayEventNext = s_PlayEventEnd = 0;
        s_PlayFirstFrame = s_Metadata.magic == kSaveMagic ? s_Metadata.difficulty[0] : 0;
        s_ObserverLeftDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        s_EscWasDown = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
        s_TabLbDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        lstrcpyA(s_PlayPath, s_Requested);
        s_Requested[0] = 0;
        s_ViewRedraw = true;
        if (s_Metadata.magic == kSaveMagic)
        {
            using Open = int (__attribute__((thiscall)) *)(void*, int);
            using Read = int (__attribute__((thiscall)) *)(void*, void*, int);
            using LoadGame = bool (__fastcall *)(const char*);
            void* file = (void*)ADDR_REPLAY_FILE;
            BYTE header[kHeaderBytes];
            s_LoadingPlayback = true;
            // CnCNet 在 Load_Game 内解析 Saved Games，入口使用文件名。
            const char* fileName = s_RequestedSave.path;
            if (HasSaveDirectory(fileName, lstrlenA(fileName))) fileName += sizeof(kSaveDirectory) - 1;
            s_SaveUnavailable = !SaveMatches(s_RequestedSave);
            bool loaded = !s_SaveUnavailable && ((Open)0x473D10u)(file, 1) &&
                          ((Read)0x473B10u)(file, header, sizeof(header)) == sizeof(header) &&
                          ((LoadGame)0x67E440u)(fileName);
            s_LoadingPlayback = false;
            DWORD frame = *(DWORD*)ADDR_FRAME;
            if (!loaded || *(int*)ADDR_GAMEMODE != s_Metadata.campaign || frame != s_PlayFirstFrame)
            {
                char log[128];
                wsprintfA(log, "replay: save restore failed loaded=%u mode=%d frame=%u expected=%u", loaded,
                          *(int*)ADDR_GAMEMODE, frame, s_PlayFirstFrame);
                LogLine(log);
                CloseEngineFile();
                EndPlayback();
                return 0x52E85Fu;
            }
            Flags() |= kPlay;
            LogLine("replay: original save loaded for playback");
            return 0x52EA9Cu;
        }
        if (s_Metadata.magic == kSkirmishMagic)
        {
            *(int*)ADDR_GAMEMODE = 5;
            Flags() |= kPlay;
            LogLine("replay: starting skirmish playback");
            s_Requested[0] = 0;
            return 0;
        }
        *(int*)ADDR_GAMEMODE = 0;
        Flags() |= kPlay;
        LogLine("replay: starting playback");
    }
    else
    {
        LogLine("replay: playback file unavailable");
        DeletePlayScenario();
        DeleteFileA(s_Requested);
        s_Requested[0] = 0;
        return 0x52E85Fu; // Select_Game 的失败收尾。
    }
    s_Requested[0] = 0;
    return 0;
}

// Start_Scenario: 客户端启动和原版入口都经过这里。
REPLAY_HOOK(Replay_ScenarioStart)
{
    (void)regs;
    if (!s_PlayFrames)
    {
        FinishRecording();
        s_FromSave = false;
        s_LoadedSave = {};
        s_InitialSpecial = *(DWORD*)ADDR_REPLAY_SPECIAL;
        s_SkirmishCaptured = false;
        s_SnapshotSize = 0;
        s_SkirmishMapPath[0] = 0;
        if (*(int*)ADDR_GAMEMODE == 5) CaptureSkirmishStart();
    }
    return 0;
}

// Select_Game: 按录像指定地图启动战役，栈上的 CampaignIndex 来自 EBP。
REPLAY_HOOK(Replay_PlayStart)
{
    if (s_PlayFrames)
    {
        // 原生录像头含显示/音量/按键设置；只保留影响战役的难度字段。
        for (unsigned i = 0; i < sizeof(s_OldOptions) / sizeof(s_OldOptions[0]); ++i)
            if (i != 1 && i != 2) ((unsigned*)ADDR_REPLAY_OPTIONS)[i] = s_OldOptions[i];
        if (s_Metadata.magic == kSkirmishMagic)
        {
            *(int*)((char*)regs + REG_OFF_EBP) = -1;
            if (!RestoreSkirmishStart())
            {
                LogLine("replay: skirmish start restore failed");
                CloseEngineFile();
                Flags() &= ~kPlay;
                EndPlayback();
                return 0x52E85Fu;
            }
            SetPlayScenarioName();
            *(DWORD*)ADDR_REPLAY_SPECIAL = s_Metadata.special;
            return 0;
        }
        *(int*)((char*)regs + REG_OFF_EBP) = s_Metadata.campaign;
        *(DWORD*)(Scenario() + 0x60C) = s_Metadata.difficulty[0];
        *(DWORD*)(Scenario() + 0x610) = s_Metadata.difficulty[1];
        *(DWORD*)ADDR_REPLAY_SPECIAL = s_Metadata.special;
    }
    return 0;
}

// 录像打开或场景加载失败时，走 Select_Game 的失败收尾。
REPLAY_HOOK(Replay_StartFailed)
{
    (void)regs;
    if (s_PlayFrames)
    {
        CloseEngineFile();
        Flags() &= ~kPlay;
        EndPlayback();
        LogLine("replay: could not open recording or load scenario");
        return 0x52E85Fu;
    }
    return 0;
}

// Select_Game: Start_Scenario 成功后、原生录像写入判定前。
REPLAY_HOOK(Replay_RecordStart)
{
    if (s_PlayFrames)
    {
        // EBP 在 Select_Game 其余路径仍是 -1 哨兵。
        *(int*)((char*)regs + REG_OFF_EBP) = -1;
        LogLine("replay: playback scenario loaded");
        return 0;
    }
    return 0;
}

static void PlayClickMarkers(DWORD count)
{
    const DWORD types = *(const DWORD*)(ADDR_ANIMTYPE_ARR + OFF_VECTOR_COUNT);
    auto* items = *(void* const**)(ADDR_ANIMTYPE_ARR + OFF_VECTOR_ITEMS);
    using Allocate = void* (__cdecl *)(DWORD);
    using Construct = void* (__attribute__((thiscall)) *)(void*, void*, const int*, int, int, DWORD, int, int);
    for (DWORD i = 0; i < count; ++i)
    {
        const auto& marker = s_ClickMarkers[i];
        if (marker.type >= types || !items[marker.type]) continue;
        if (void* storage = ((Allocate)0x7C8E17u)(0x1C8))
            ((Construct)0x421EA0u)(storage, items[marker.type], marker.position, 0, 1, 0x600, 0, 0);
    }
}

REPLAY_HOOK(Replay_ClickMarker)
{
    if (!s_CaptureInputMarkers || s_ClickMarkerCount == kMaxClickMarkers) return 0;
    const auto* stack = *(const DWORD**)((char*)regs + REG_OFF_ESP);
    if (stack[0] != 0x4D7F98u) return 0; // 本地地图点击创建的标记。
    const auto* items = *(const void* const**)(ADDR_ANIMTYPE_ARR + OFF_VECTOR_ITEMS);
    const DWORD count = *(const DWORD*)(ADDR_ANIMTYPE_ARR + OFF_VECTOR_COUNT);
    for (DWORD i = 0; i < count; ++i)
    {
        if (items[i] != (const void*)stack[1]) continue;
        auto& marker = s_ClickMarkers[s_ClickMarkerCount++];
        marker.type = i;
        memcpy(marker.position, (const void*)stack[2], sizeof(marker.position));
        break;
    }
    return 0;
}

// 主循环到达录像尾部时走常规会话收尾，不让引擎把尾部元数据读成帧。
REPLAY_HOOK(Replay_Frame)
{
    (void)regs;
    s_CaptureInputMarkers = false;
    const DWORD clickMarkers = s_ClickMarkerCount;
    s_ClickMarkerCount = 0;
    DWORD frame = *(DWORD*)ADDR_FRAME;
    if (s_PlayFrames && (frame < s_PlayFirstFrame || frame - s_PlayFirstFrame >= s_PlayFrames))
    {
        *(BYTE*)ADDR_ISACTIVE = 0;
        return 0x55D859u;
    }
    if (s_PlayFrames && frame == s_PlayFirstFrame && s_Metadata.magic == kSkirmishMagic)
        LogSkirmishCountries("play");
    if (Replay_PlaybackActive())
    {
        using Read = int (__attribute__((thiscall)) *)(void*, void*, int);
        const auto read = (Read)0x473B10u;
        void* file = (void*)ADDR_REPLAY_FILE;
        if (frame == s_PlayFirstFrame)
        {
            BYTE* scenario = Scenario();
            if (!scenario || read(file, s_Data, kInitialRandomBytes) != kInitialRandomBytes)
            {
                LogLine("replay: initial RNG state missing");
                *(BYTE*)ADDR_ISACTIVE = 0;
                return 0x55D859u;
            }
            memcpy(scenario + OFF_SCEN_RANDOM, s_Data, SIZE_SCEN_RANDOM);
            memcpy((void*)ADDR_RANDOM_GLOBAL, s_Data + SIZE_SCEN_RANDOM, SIZE_SCEN_RANDOM);
        }
        DWORD header[2];
        if (read(file, header, sizeof(header)) != sizeof(header) || header[0] > kMaxClickMarkers)
        {
            LogLine("replay: frame presentation header missing");
            *(BYTE*)ADDR_ISACTIVE = 0;
            return 0x55D859u;
        }
        const DWORD markerBytes = header[0] * sizeof(ClickMarker);
        if (markerBytes && read(file, s_ClickMarkers, markerBytes) != (int)markerBytes)
        {
            LogLine("replay: frame click markers missing");
            *(BYTE*)ADDR_ISACTIVE = 0;
            return 0x55D859u;
        }
        if (header[1] <= 6) *(DWORD*)ADDR_GAMEOPT = header[1];
        if (markerBytes) PlayClickMarkers(header[0]);
        return 0;
    }
    void* tactical = *(void**)ADDR_TACTICAL;
    if ((Flags() & kPlay) || !*(BYTE*)ADDR_SCEN_STARTED || !Scenario() || !tactical) return 0;
    if (s_File && frame < s_NextFrame && frame != s_Frame) FinishRecording();
    if (!s_Attempted && Replay_AutoRecord()) StartRecording(frame);
    if (!s_File || frame != s_NextFrame) return 0;

    const DWORD prefix = s_RecordFrames == 0 ? kInitialRandomBytes : 0;
    if (prefix)
    {
        memcpy(s_Data, Scenario() + OFF_SCEN_RANDOM, SIZE_SCEN_RANDOM);
        memcpy(s_Data + SIZE_SCEN_RANDOM, (const void*)ADDR_RANDOM_GLOBAL, SIZE_SCEN_RANDOM);
    }
    DWORD* presentation = (DWORD*)(s_Data + prefix);
    presentation[0] = clickMarkers;
    presentation[1] = *(const DWORD*)ADDR_GAMEOPT;
    const DWORD markerBytes = clickMarkers * sizeof(ClickMarker);
    memcpy(presentation + 2, s_ClickMarkers, markerBytes);
    DWORD* data = (DWORD*)(s_Data + prefix + sizeof(DWORD) * 2 + markerBytes);
    using CameraPos = void (__attribute__((thiscall)) *)(void*, DWORD*);
    ((CameraPos)ADDR_REPLAY_CAM_POS)(tactical, data);
    const DWORD count = *(DWORD*)ADDR_SELOBJ_COUNT;
    void* const* selected = *(void***)ADDR_SELOBJ_ITEMS;
    data[2] = count <= 4096 && selected ? count : 0;
    data[3] = 0;
    DWORD end = 4;
    for (DWORD i = 0; i < data[2]; ++i)
    {
        DWORD target[2];
        FN_TGT_OBJ(target, selected[i]);
        DWORD type = target[1] & 0xffu;
        DWORD value = type ? (type << 24) | (target[0] & 0xffffffu) : 0xffffffffu;
        data[end++] = value;
        data[3] += value;
    }
    data[end++] = *(DWORD*)ADDR_REPLAY_TEAM_EVENT;
    data[end++] = *(DWORD*)ADDR_REPLAY_TEAM_NUMBER;
    data[end++] = 0;
    s_Frame = frame;
    s_FrameBytes = prefix + markerBytes + (end + 2) * sizeof(DWORD);
    return 0;
}

// 源环事件已通过所属方、到期帧和执行位检查；此时尚未进入 MegaMissionList。
REPLAY_HOOK(Replay_CaptureEvents)
{
    const bool recording = s_FrameBytes && s_Frame == *(DWORD*)ADDR_FRAME;
    if (!recording && (!Replay_PlaybackActive() || s_EventMismatchLogged)) return 0;
    const DWORD offset = *(const DWORD*)((char*)regs + REG_OFF_ECX) * 3u;
    const auto* event = (const BYTE*)(ADDR_DO_BUF + offset);
    if (event[0] == 12 || event[0] == 0x22) return 0; // 本地菜单/暂停
    if (!recording)
    {
        const BYTE* expected = s_Data + s_PlayEventNext * EVT_SIZE;
        DWORD same = 0;
        if (s_PlayEventNext < s_PlayEventEnd)
            while (same < EVT_SIZE && expected[same] == event[same]) ++same;
        if (same != EVT_SIZE)
        {
            char log[128];
            wsprintfA(log, "replay: source event differs frame=%u index=%u type=%u scheduled=%u state=%u",
                      *(DWORD*)ADDR_FRAME, s_PlayEventNext, event[0], Read32(event + 3), event[1]);
            LogLine(log);
            s_EventMismatchLogged = true;
        }
        else ++s_PlayEventNext;
        return 0;
    }
    DWORD* count = (DWORD*)(s_Data + s_FrameBytes - sizeof(DWORD));
    if (*count < DO_CAP)
        memcpy(s_Data + s_FrameBytes + (*count)++ * EVT_SIZE, event, EVT_SIZE);
    return 0;
}

REPLAY_HOOK(Replay_WriteFrame)
{
    (void)regs;
    const BYTE* scenario = Scenario();
    if (Replay_PlaybackActive())
    {
        if (!*(const BYTE*)ADDR_ISACTIVE) return 0;
        if (!s_EventMismatchLogged && s_PlayEventNext != s_PlayEventEnd)
        {
            char log[96];
            wsprintfA(log, "replay: source event missing frame=%u accepted=%u expected=%u",
                      *(DWORD*)ADDR_FRAME, s_PlayEventNext, s_PlayEventEnd);
            LogLine(log);
            s_EventMismatchLogged = true;
        }
        using Read = int (__attribute__((thiscall)) *)(void*, void*, int);
        DWORD expected[kFrameChecksumsBytes / sizeof(DWORD)];
        if (((Read)0x473B10u)((void*)ADDR_REPLAY_FILE, expected, sizeof(expected)) != sizeof(expected))
        {
            LogLine("replay: frame checkpoint missing");
            *(BYTE*)ADDR_ISACTIVE = 0;
            return 0;
        }
        if (s_CheckpointMismatches != 15 && scenario)
        {
            DWORD current[kFrameChecksumsBytes / sizeof(DWORD)] = {
                HashBytes(2166136261u, scenario + OFF_SCEN_RANDOM, SIZE_SCEN_RANDOM),
                HashBytes(2166136261u, (const BYTE*)ADDR_RANDOM_GLOBAL, SIZE_SCEN_RANDOM)
            };
            ReplayWorldHashes(current[2], current[3]);
            const char* const names[] = { "scenario RNG", "global RNG", "world positions/health", "unit IDs" };
            for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
            {
                const unsigned bit = 1u << i;
                if ((s_CheckpointMismatches & bit) || current[i] == expected[i]) continue;
                char log[112];
                wsprintfA(log, "replay: %s differs frame=%u actual=%08X expected=%08X",
                          names[i], *(DWORD*)ADDR_FRAME, current[i], expected[i]);
                LogLine(log);
                s_CheckpointMismatches |= bit;
            }
        }
        return 0;
    }
    if (!s_FrameBytes) return 0;
    DWORD events = Read32(s_Data + s_FrameBytes - sizeof(DWORD));
    DWORD bytes = s_FrameBytes + events * EVT_SIZE + kFrameChecksumsBytes;
    if (bytes > kMaxFrameBytes || bytes > kMaxBytes - s_WrittenBytes)
    {
        FinishRecording();
        s_Attempted = true;
        LogLine("replay: recording stopped at size limit");
        return 0;
    }
    DWORD checkpoint[kFrameChecksumsBytes / sizeof(DWORD)] = {
        scenario ? HashBytes(2166136261u, scenario + OFF_SCEN_RANDOM, SIZE_SCEN_RANDOM) : 0,
        HashBytes(2166136261u, (const BYTE*)ADDR_RANDOM_GLOBAL, SIZE_SCEN_RANDOM)
    };
    ReplayWorldHashes(checkpoint[2], checkpoint[3]);
    memcpy(s_Data + bytes - sizeof(checkpoint), checkpoint, sizeof(checkpoint));
    if (!AppendFrame(s_Data, bytes))
    {
        FailRecordingWrite();
        return 0;
    }
    s_WrittenBytes += bytes;
    ++s_RecordFrames;
    s_NextFrame = s_Frame + 1;
    s_FrameBytes = 0;
    return 0;
}

REPLAY_HOOK(Replay_Outcome)
{
    bool result = *(BYTE*)ADDR_REPLAY_WINS || *(BYTE*)ADDR_REPLAY_LOSES;
    if (s_PlayFrames && result)
    {
        *(BYTE*)ADDR_ISACTIVE = 0;
        *(DWORD*)((char*)regs + REG_OFF_EBX) = 0; // 55D347 以 EBX=0 判定 GameActive。
        return 0x55D347u;
    }
    if ((Campaign() && result) || *(BYTE*)ADDR_REPLAY_RESTART) FinishRecording();
    return 0;
}

REPLAY_HOOK(Replay_SkipAutosave)
{
    (void)regs;
    return s_PlayFrames ? 0x55DC99u : 0;
}

// ESC 菜单的退出/放弃在播放中走 Queue_Exit 排队 EXIT 事件，但播放不派发本机事件；
// 写主循环活动位(与原生 ESC 退出 Queue_AI 同一出口)，让 Main_Loop 返回后
// 由 Main_Game 正常收尾并走到 Replay_CloseSession 清理回放状态。
REPLAY_HOOK(Replay_QueueExit)
{
    if (!s_PlayFrames || s_LoadingPlayback) return 0;
    *(volatile unsigned char*)ADDR_REPLAY_END_QUIT = 1;
    *(volatile unsigned char*)ADDR_ISACTIVE = 0;
    using EmergencyExit = void (__cdecl *)(void);
    ((EmergencyExit)0x6BEC60u)();
    return 0;
}

// 主窗口的 SC_CLOSE 在原版消息过程里被直接吞掉。回放期间把它转成原生
// Emergency_Exit，确保设置页和窗口关闭按钮共享同一清理路径。
REPLAY_HOOK(Replay_WindowClose)
{
    if (!s_PlayFrames || s_LoadingPlayback) return 0;
    *(volatile unsigned char*)ADDR_REPLAY_END_QUIT = 1;
    *(volatile unsigned char*)ADDR_ISACTIVE = 0;
    using EmergencyExit = void (__cdecl *)(void);
    ((EmergencyExit)0x6BEC60u)();
    return 0;
}

REPLAY_HOOK(Replay_SkirmishAssignmentInputs)
{
    (void)regs;
    if (*(const int*)ADDR_GAMEMODE == 5) SkirmishAssignmentInputs();
    return 0;
}

REPLAY_HOOK(Replay_AssignHousesSkirmish)
{
    if (*(const int*)ADDR_GAMEMODE == 5)
    {
        if (s_PlayFrames) RestoreSkirmishTopology(false);
        else if (s_SkirmishInputsCaptured) CaptureSkirmishTopology();
    }
    // 0x68AD04 replaces the post-call mov edx,[CurrentPlayer].  The native
    // AssignHouses call at 0x68ACFF must remain in its original stack frame.
    if (regs) *(DWORD*)((char*)regs + REG_OFF_EDX) = *(DWORD*)ADDR_CURPLAYER;
    return 0x68AD0Au;
}

// 保留完整状态字节；0x64740C 的原生读法会清掉 bit 0，且非战役跳过第 0 帧。
REPLAY_HOOK(Replay_QueueAI)
{
    (void)regs;
    if (!Replay_PlaybackActive()) return 0;
    SuppressPlaybackInput();
    using Read = int (__attribute__((thiscall)) *)(void*, void*, int);
    const auto read = (Read)0x473B10u;
    void* file = (void*)ADDR_REPLAY_FILE;
    auto& queued = *(DWORD*)ADDR_DO_COUNT;
    auto& tail = *(DWORD*)ADDR_DO_NEXT;
    DWORD count;
    if (read(file, &count, sizeof(count)) == sizeof(count) && count <= DO_CAP && tail < DO_CAP)
    {
        const DWORD bytes = count * EVT_SIZE;
        if (!bytes || read(file, s_Data, bytes) == (int)bytes)
        {
            // 录像已含实录从延迟队列重新入环的命令；该路径在回放里也会自然运行。
            // 只执行录像在本帧接受的源事件；未到期事件由各自的录像帧提供。
            if (queued && !s_ReplacedSourceLogged)
            {
                const auto* event = (const BYTE*)(ADDR_DO_BUF + *(DWORD*)ADDR_DO_HEAD * EVT_SIZE);
                char log[112];
                wsprintfA(log, "replay: replaced native source frame=%u count=%u first=%u scheduled=%u",
                          *(DWORD*)ADDR_FRAME, queued, event[0], Read32(event + 3));
                LogLine(log);
                s_ReplacedSourceLogged = true;
            }
            *(DWORD*)ADDR_DO_HEAD = tail;
            using GetClock = DWORD (WINAPI*)();
            const auto clock = *(GetClock*)0x7E1530u;
            for (DWORD i = 0; i < count; ++i)
            {
                memcpy((BYTE*)(ADDR_DO_BUF + tail * EVT_SIZE), s_Data + i * EVT_SIZE, EVT_SIZE);
                ((DWORD*)ADDR_DO_PAR)[tail] = clock();
                tail = (tail + 1u) & DO_MASK;
            }
            queued = count;
            s_PlayEventNext = 0;
            s_PlayEventEnd = count;
            return 0x647594u; // 事件已进入原生源环，跳过原生临时缓冲复制。
        }
    }
    char log[96];
    wsprintfA(log, "replay: cannot stage events frame=%u queued=%u", *(DWORD*)ADDR_FRAME, queued);
    LogLine(log);
    return 0x6474A9u;
}

// Main_Game: 原生录像已关闭，尚未清除播放位和恢复鼠标。
REPLAY_HOOK(Replay_CloseSession)
{
    (void)regs;
    FinishRecording();
    EndPlayback();
    return 0;
}

// Main_Game: 原对局已清理。客户端 shim 的下一局入口会直接结束进程，
// 有离线回放请求时，走原版 Select_Game，再交回正常 Main_Game 循环。
REPLAY_HOOK(Replay_NextSession)
{
    if (!s_Requested[0] || !Offline()) return 0;
    using SelectGame = bool (__fastcall *)(bool);
    LogLine("replay: entering offline session");
    bool loaded = ((SelectGame)ADDR_REPLAY_SELECT_GAME)(true);
    if (s_Requested[0]) DeleteFileA(s_Requested);
    s_Requested[0] = 0;
    if (!loaded)
    {
        const wchar_t* message = Lang_IsChinese() ? L"无法载入录像或恢复录像起点。" :
                                                   L"Could not load the replay or restore its starting point.";
        if (s_MapUnavailable)
            message = Lang_IsChinese() ? L"录像所用的原始地图已丢失或内容发生变化。" :
                                        L"The original map used by this replay is missing or has changed.";
        else if (s_SaveUnavailable)
            message = Lang_IsChinese() ? L"录像所用的原始存档已丢失或内容发生变化。" :
                                        L"The original save used by this replay is missing or has changed.";
        MessageBoxW(NULL, message, L"MOExperience", MB_OK | MB_ICONWARNING);
        DeletePlayScenario();
    }
    *(DWORD*)((char*)regs + REG_OFF_EAX) = loaded ? 1 : 0;
    return 0x48CFAFu;
}

REPLAY_HOOK(Replay_Shutdown)
{
    (void)regs;
    FinishRecording();
    if (s_Requested[0]) DeleteFileA(s_Requested);
    if (s_PlayPath[0])
    {
        CloseEngineFile();
        EndPlayback();
    }
    DeletePlayScenario();
    return 0;
}

REPLAY_HOOK(Replay_Input)
{
    if (!Replay_PlaybackActive())
    {
        s_CaptureInputMarkers = !(Flags() & kPlay) && Offline() && *(BYTE*)ADDR_SCEN_STARTED &&
                                (s_File || !s_Attempted);
        return 0;
    }
    *(DWORD*)((char*)regs + REG_OFF_ECX) = Flags();
    return 0x55D883u;
}

// 允许原生热键映射处理显示命令，包括重新绑定后的 Ares FPS Counter。
REPLAY_HOOK(Replay_KeyboardCommand)
{
    if (!Replay_PlaybackActive()) return 0;
    void* command = *(void**)((char*)regs + REG_OFF_ESI);
    using GetName = const char* (__attribute__((thiscall)) *)(void*);
    const char* name = ((GetName)(*(void***)command)[1])(command);
    return name && (lstrcmpiA(name, "FPSCounter") == 0 || lstrcmpiA(name, "FPS Counter") == 0)
        ? 0 : 0x55E155u;
}

// 侧栏页签按控件几何投递，兼顾回放显示的原玩家侧栏。
static void PollSidebarTabs(bool focused)
{
    const bool down = focused && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool tapped = down && !s_TabLbDown;
    s_TabLbDown = down;
    if (!tapped || *(volatile int*)ADDR_SPECIAL_DIALOG || Replay_GlobalView()) return;
    int mx, my;
    if (!GtMouseGameXY(&mx, &my)) return;
    auto* sidebar = (BYTE*)ADDR_MAP_INSTANCE;
    const int active = *(int*)(sidebar + ADDR_SB_ACTIVE_TAB);
    for (int tab = 0; tab < 4; ++tab)
    {
        if (tab == active) continue;
        const auto* gadget = (const int*)(ADDR_SB_TABGADGET + (unsigned)tab * ADDR_SB_TABGADGET_STEP);
        const int x = gadget[3], y = gadget[4], w = gadget[5], h = gadget[6];
        if (w <= 0 || h <= 0 || w > 512 || h > 256) continue;
        if (mx < x || mx >= x + w || my < y || my >= y + h) continue;
        using CanTab = unsigned char (__attribute__((thiscall)) *)(void*);
        using SetTab = void (__attribute__((thiscall)) *)(void*, int);
        using Repaint = void (__attribute__((thiscall)) *)(void*, int);
        if (!((CanTab)ADDR_SB_CAN_TAB)((void*)(ADDR_SB_TABS + (unsigned)tab * ADDR_SB_TAB_STRIDE))) return;
        ((SetTab)ADDR_SB_SET_TAB)(sidebar, tab);
        ((Repaint)ADDR_SB_REPAINT)(sidebar, tab);
        *(volatile unsigned char*)ADDR_SB_REDRAW = 1;
        *(volatile unsigned char*)ADDR_SB_NEEDBG = 1;
        char log[48];
        wsprintfA(log, "replay: sidebar tab=%d", tab);
        LogLine(log);
        return;
    }
}

// 播放仍读取每帧的录制镜头；全局视角仅替换传给本地渲染器的位置。
REPLAY_HOOK(Replay_Camera)
{
    if (!s_PlayFrames) return 0;
    const bool focused = GtGameFocused();
    {
        // 播放不执行 EventOut；ESC 直接请求本地菜单。
        const bool esc = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
        if (esc && !s_EscWasDown && !*(volatile int*)ADDR_SPECIAL_DIALOG && focused)
            *(volatile int*)ADDR_SPECIAL_DIALOG = 1;
        s_EscWasDown = esc;
    }
    if (!s_LoadingPlayback && Offline()) PollSidebarTabs(focused);
    auto* tactical = *(BYTE**)ADDR_TACTICAL;
    if (!tactical) return 0;
    bool toggle = focused && (GetAsyncKeyState(VK_F8) & 0x8000);
    if (toggle && !s_ViewKeyDown) Replay_SetGlobalView(!Replay_GlobalView());
    s_ViewKeyDown = toggle;
    const bool global = Replay_GlobalView();

    const bool right = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    if (!right) s_ObserverPanelDrag = false;
    if (global && PollObserverSelection(tactical, focused, right)) s_ObserverPanelDrag = true;
    int x, y;
    const RECT* view = (const RECT*)ADDR_VIEWBOUNDS; // 引擎布局为 X、Y、宽、高。
    bool held = focused && right && !*(int*)ADDR_SPECIAL_DIALOG && !s_ObserverPanelDrag &&
                GtMouseGameXY(&x, &y);
    if (held)
    {
        POINT mouse = { x - view->left, y - view->top };
        auto* display = (BYTE*)ADDR_MAP_INSTANCE;
        if (!s_Dragging && mouse.x >= 0 && mouse.x < view->right && mouse.y >= 0 && mouse.y < view->bottom)
        {
            s_OldCoastAllowed = display[OFF_SCROLL_COAST_ALLOWED];
            s_OldRightDrag = display[OFF_SCROLL_RIGHT_DRAG];
            s_OldRightAnchor = *(POINT*)(display + OFF_SCROLL_RIGHT_ANCHOR);
            *(POINT*)(display + OFF_SCROLL_RIGHT_ANCHOR) = mouse;
            display[OFF_SCROLL_RIGHT_DRAG] = 0;
            s_Dragging = true;
            s_ViewerCamera = true;
        }
        if (s_Dragging)
        {
            using ScrollCoast = void (__attribute__((thiscall)) *)(void*, const POINT*);
            auto& active = *(BYTE*)ADDR_TACTICAL_ACTIVE;
            const BYTE old = active;
            active = 1; // ScrollCoast 只在战术输入活动时更新镜头。
            ((ScrollCoast)ADDR_REPLAY_SCROLL_COAST)(display, &mouse);
            active = old;
        }
    }
    else EndCameraDrag();
    // 原生播放不运行 Tactical::AI；由既有 Set_Tactical_Position 提交滚动目标。
    if ((global || s_ViewerCamera) && *(DWORD*)ADDR_FRAME != s_PlayFirstFrame)
        *(POINT*)(*(DWORD*)((char*)regs + REG_OFF_ESP) + 0x10) = *(const POINT*)(tactical + OFF_TACTICAL_DESIRED_POS);
    return 0;
}

REPLAY_HOOK(Replay_RenderStart)
{
    if (!s_PlayFrames || s_LoadingPlayback) return 0;
    s_DrawGlobal = Replay_GlobalView();
    if (s_DrawGlobal) Replay_ObserverTarget();
    auto* args = (DWORD*)*(DWORD*)((char*)regs + REG_OFF_ESP);
    // 视角切换时三层绘制都强制重画，并清掉战术层缓存；侧栏/雷达标志在切换处已置位。
    if (s_ViewRedraw)
    {
        auto* tactical = *(BYTE**)ADDR_TACTICAL;
        if (tactical)
        {
            tactical[0xD7C] = 1;
            tactical[0xD7D] = 1;
        }
        args[2] = 1;
        if (args[3] == 2 || args[3] == 3) s_ViewRedraw = false;
    }
    return 0;
}

REPLAY_HOOK(Replay_RenderEnd)
{
    (void)regs;
    s_DrawGlobal = false;
    return 0;
}

REPLAY_HOOK(Replay_ObserverPick)
{
    (void)regs;
    // 仍由原版检查存活和 Limbo，只在观战点选时绕过隐形感应门槛。
    return s_PickingObserverObject ? 0x6DA43Eu : 0;
}

REPLAY_HOOK(Replay_ObserverSelection)
{
    // 保留 Ares 计算的 AL，仅在回放观战的绘制路径使用本地点选结果。
    const bool selected = s_DrawGlobal ? *(void**)((char*)regs + REG_OFF_EBP) == s_ObserverObject :
                                        *(BYTE*)((char*)regs + REG_OFF_EAX) != 0;
    return selected ? 0x6F5396u : 0x6F5E30u;
}

// TechnoClass::Select 里播放选中语音前读取 0x822CF2；观战视角只是观看，
// 不替原玩家发声（保留后续 0x637840 的选中处理）。
REPLAY_HOOK(Replay_SelectVoice)
{
    (void)regs;
    return Replay_ObserverViewActive() ? 0x6FC01Eu : 0;
}

REPLAY_HOOK(Replay_ObserverHealthBracket)
{
    auto* object = *(BYTE**)((char*)regs + REG_OFF_ESI);
    auto& eax = *(DWORD*)((char*)regs + REG_OFF_EAX);
    const bool infantry = eax == 0xF; // 原版在读 IsSelected 前比较 RTTI_INFANTRY。
    const bool selected = s_DrawGlobal ? object == s_ObserverObject : object[0x83] != 0;
    eax = (eax & ~0xFFu) | selected;
    return infantry ? 0x6F6852u : 0x6F68E8u;
}

REPLAY_HOOK(Replay_ObserverBuildingPips)
{
    if ((s_DrawGlobal && *(void**)((char*)regs + REG_OFF_ESI) == s_ObserverObject) ||
        *(BYTE*)((char*)regs + REG_OFF_EAX)) return 0x6F67B2u;
    *(DWORD*)((char*)regs + REG_OFF_ECX) = *(DWORD*)ADDR_CURPLAYER;
    return 0x6F679Au;
}

REPLAY_HOOK(Replay_ObserverUnitPips)
{
    if ((s_DrawGlobal && *(void**)((char*)regs + REG_OFF_ESI) == s_ObserverObject) ||
        *(BYTE*)((char*)regs + REG_OFF_EAX)) return 0x6F6A8Eu;
    *(DWORD*)((char*)regs + REG_OFF_EDX) = *(DWORD*)ADDR_CURPLAYER;
    return 0x6F6A74u;
}

bool Replay_ObserverViewActive()
{
    return s_PlayFrames && !s_LoadingPlayback && Offline() && Replay_GlobalView();
}

bool Replay_PlaybackActive()
{
    return s_PlayFrames && !s_LoadingPlayback && Offline();
}

void* Replay_ObserverTarget()
{
    if (!Replay_ObserverViewActive()) return NULL;
    if (s_ObserverObject && (!OU_PtrAliveRaw(s_ObserverObject, s_ObserverObjectId) ||
                            !OU_TechAliveRaw(s_ObserverObject))) s_ObserverObject = NULL;
    return s_ObserverObject;
}

REPLAY_HOOK(Replay_ShroudLevel)
{
    if (!s_DrawGlobal) return 0;
    // 走 GetLevel 自己的返回路径，-1 表示该格不绘制黑幕或雾。
    *(DWORD*)((char*)regs + REG_OFF_EAX) = (DWORD)-1;
    return 0x6D8ACDu;
}

REPLAY_HOOK(Replay_FoggedObjects)
{
    (void)regs;
    return s_DrawGlobal ? 0x6D3650u : 0;
}

REPLAY_HOOK(Replay_FoggedBuilding)
{
    (void)regs;
    return s_DrawGlobal ? 0x6D999Cu : 0;
}

REPLAY_HOOK(Replay_RadarShroud)
{
    auto& eax = *(DWORD*)((char*)regs + REG_OFF_EAX);
    // 副本中的短跳转不会重定位，直接接回引擎的两个分支。
    if ((s_PlayFrames && !s_LoadingPlayback && Replay_GlobalView()) || (eax & 0xFFu) == 0) {
        return 0x653B35u;
    }
    // 补回钩点覆盖的 mov eax,[GameHWND]，接着执行原版比较。
    eax = *(const DWORD*)ADDR_GAME_HWND;
    return 0x653B2Cu;
}

REPLAY_HOOK(Replay_RadarCellShroud)
{
    (void)regs;
    return s_PlayFrames && !s_LoadingPlayback && Replay_GlobalView() ? 0x655D5Du : 0;
}

// 播放跳过输入循环里的侧栏 AI，在绘制前读取观战卡片需要的统计。
REPLAY_HOOK(Replay_ObserverCards)
{
    if (!s_PlayFrames || s_LoadingPlayback || !Offline() || !Replay_GlobalView()) return 0;
    void** houses = *(void***)ADDR_HOUSES_ITEMS;
    int count = *(int*)ADDR_HOUSES_COUNT;
    if (!houses || count < 1 || count > 64) return 0;
    auto** panel = (void**)kObserverPanel;
    if (!s_ObserverPanel)
    {
        for (unsigned i = 0; i < sizeof(s_OldPanel) / sizeof(DWORD); ++i) s_OldPanel[i] = ((DWORD*)kObserverPanel)[i];
        s_OldPanelCount = *(int*)kObserverCount;
        s_ObserverPanel = true;
    }
    int entries = 0;
    for (int i = 0; i < count && entries < 8; ++i)
    {
        auto* house = (BYTE*)houses[i];
        auto* type = house ? *(BYTE**)(house + OFF_HOUSE_TYPE) : NULL;
        if (!type || type[OFF_HTYPE_PASSIVE] || house == *(BYTE**)kObserverHouse) continue;
        panel[entries] = house;
        int kills = 0;
        for (int j = 0; j < 20; ++j)
            kills += ((const int*)(house + 0x53E4))[j] + ((const int*)(house + 0x5438))[j];
        ((int*)0x884BB4u)[entries] = kills;
        ((int*)0x884BD4u)[entries] = *(int*)(house + 0x2E8) + *(int*)(house + 0x2F0) +
                                      *(int*)(house + 0x2F4) + *(int*)(house + 0x2F8);
        void* economy = house + 0x24;
        using AvailableMoney = int (__stdcall *)(void*);
        int credits = ((AvailableMoney)(*(void***)economy)[6])(economy);
        ((int*)0x884BF4u)[entries] = credits > 0 ? credits : 0;
        int scheme = *(int*)(house + OFF_HOUSE_COLORSCHEME);
        auto** schemes = *(void***)ADDR_SCHEME_ITEMS;
        ((void**)0x884C14u)[entries] = schemes && scheme >= 0 && scheme < *(int*)ADDR_SCHEME_COUNT ? schemes[scheme] : NULL;
        ++entries;
    }
    *(int*)kObserverCount = entries;
    if (!entries) return 0;
    auto* stack = (BYTE*)*(DWORD*)((char*)regs + REG_OFF_ESP);
    *(DWORD*)(stack + 0x18) = *(DWORD*)((char*)regs + REG_OFF_ESI);
    return 0x6A956Eu;
}

REPLAY_HOOK(Replay_ObserverSidebar)
{
    if (!s_ObserverPanel || !s_PlayFrames || !Offline() || !Replay_GlobalView()) return 0;
    *(DWORD*)((char*)regs + REG_OFF_EBX) = *(DWORD*)kObserverHouse;
    return 0x6A95A9u;
}
