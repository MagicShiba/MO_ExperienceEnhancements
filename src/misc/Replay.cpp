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
constexpr DWORD kMagic = 0x31524F4D; // MOR1
constexpr DWORD kCaptureMagic = 0x32524F4D; // MOR2
constexpr DWORD kSaveMagic = 0x33524F4D; // MOR3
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
static_assert(sizeof(Footer) == 24, "MOR1 footer layout");

struct SaveReference
{
    char path[MAX_PATH];
    DWORD bytes;
    DWORD checksum;
};
static_assert(sizeof(SaveReference) == 268, "MOR3 save reference layout");

static char s_Recording[MAX_PATH];
static char s_Requested[MAX_PATH];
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
static DWORD s_InitialSpecial;
alignas(DWORD) static BYTE s_Data[28 + 4096 * 4 + DO_CAP * EVT_SIZE];
static unsigned s_PlayFrames;
static DWORD s_PlayFirstFrame;
static unsigned s_OldOptions[0xB8 / 4];
static unsigned s_OldSpecial;
static unsigned s_OldBuildLevel;
static bool s_ViewRedraw;
static bool s_ViewKeyDown;
static bool s_Dragging;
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
    const wchar_t* title = (const wchar_t*)(scenario + OFF_SCEN_UINAME_LOADED);
    if (!*title) title = (const wchar_t*)(scenario + OFF_SCEN_NAME);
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

static bool FingerprintSave(const char* path, DWORD* bytes, DWORD* checksum)
{
    if (!SavePathValid(path)) return false;
    char full[MAX_PATH];
    const char* dir = GtGameDir();
    if (!*dir || lstrlenA(dir) + lstrlenA(path) + 2 > MAX_PATH) return false;
    wsprintfA(full, "%s\\%s", dir, path);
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

static bool SaveMatches(const SaveReference& save)
{
    DWORD size, checksum;
    return FingerprintSave(save.path, &size, &checksum) && size == save.bytes && checksum == save.checksum;
}

static DWORD Hash(const BYTE* bytes, DWORD size, const Footer& footer, const SaveReference* save)
{
    DWORD hash = HashBytes(2166136261u, bytes, size);
    if (save) hash = HashBytes(hash, (const BYTE*)save, sizeof(*save));
    return HashBytes(hash, (const BYTE*)&footer, sizeof(Footer) - sizeof(DWORD));
}

static unsigned Validate(const BYTE* bytes, DWORD size, bool campaign, DWORD firstFrame)
{
    if (size < kHeaderBytes) return 0;
    // 地图名必须是引擎可解析的本地文件名。
    unsigned name = 12;
    while (name < 12 + 260 && bytes[name])
    {
        if (campaign && (bytes[name] == '\\' || bytes[name] == '/' || bytes[name] == ':')) return 0;
        ++name;
    }
    if (name < 12 + 4 || name == 12 + 260 || bytes[name]) return 0;

    unsigned frames = 0;
    for (DWORD pos = kHeaderBytes; pos < size; ++frames)
    {
        // 镜头 XY、选中数、选中校验和、目标数组、组队命令与编号、事件数、事件数组。
        if (size - pos < 28) return 0;
        DWORD selected = Read32(bytes + pos + 8);
        if (selected > 4096 || selected > (size - pos - 28) / 4) return 0;
        pos += 24 + selected * 4;
        DWORD events = Read32(bytes + pos);
        pos += 4;
        if (events > DO_CAP || events > (size - pos) / EVT_SIZE) return 0;
        for (DWORD i = 0; i < events; ++i, pos += EVT_SIZE)
            if (Read32(bytes + pos + 3) != firstFrame + frames) return 0;
    }
    return frames;
}

static bool Inspect(HANDLE file, Footer* footer, unsigned* frames, bool recorded, SaveReference* save)
{
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file, &length) || length.QuadPart <= (LONGLONG)sizeof(Footer) ||
        length.QuadPart > kMaxBytes) return false;
    DWORD size = (DWORD)length.QuadPart;
    if (recorded && size > kMaxBytes - sizeof(Footer)) return false;
    HANDLE mapping = CreateFileMappingA(file, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!mapping) return false;
    const BYTE* bytes = (const BYTE*)MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    *frames = 0;
    if (bytes)
    {
        if (!recorded)
        {
            size -= sizeof(Footer);
            const BYTE* tail = bytes + size;
            *footer = { Read32(tail), (int)Read32(tail + 4),
                        { Read32(tail + 8), Read32(tail + 12) }, Read32(tail + 16), Read32(tail + 20) };
        }
        bool saved = footer->magic == kSaveMagic;
        if (saved && !recorded)
        {
            if (size >= kHeaderBytes + sizeof(*save))
            {
                size -= sizeof(*save);
                // 尾部可能不按 DWORD 对齐。
                const BYTE* reference = bytes + size;
                for (unsigned i = 0; i < sizeof(save->path); ++i) save->path[i] = reference[i];
                save->bytes = Read32(reference + MAX_PATH);
                save->checksum = Read32(reference + MAX_PATH + 4);
            }
            else size = 0;
        }
        bool campaign = footer->magic == kMagic && footer->campaign >= 0 &&
            footer->campaign < *(int*)ADDR_REPLAY_CAMPAIGN_COUNT &&
            footer->difficulty[0] <= 2 && footer->difficulty[1] <= 2;
        bool saveValid = saved && size && (footer->campaign == 0 || footer->campaign == 5) &&
                         save->bytes && SavePathValid(save->path);
        if (campaign || saveValid || (recorded && footer->magic == kCaptureMagic))
        {
            *frames = Validate(bytes, size, campaign, campaign ? 0 : footer->difficulty[0]);
            if (*frames)
            {
                DWORD hash = Hash(bytes, size, *footer, saved ? save : NULL);
                if (!campaign && *frames > 0xffffffffu - footer->difficulty[0]) *frames = 0;
                if (!recorded && footer->checksum != hash) *frames = 0;
                footer->checksum = hash;
            }
        }
        UnmapViewOfFile(bytes);
    }
    CloseHandle(mapping);
    return *frames != 0;
}

static bool ReadReplay(const wchar_t* path, Footer* footer, unsigned* frames, SaveReference* save)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool valid = Inspect(file, footer, frames, false, save);
    CloseHandle(file);
    return valid;
}

static bool SetEngineFile(const char* path)
{
    using SetName = const char* (__attribute__((thiscall)) *)(void*, const char*);
    const char* name = ((SetName)ADDR_REPLAY_SET_NAME)((void*)ADDR_REPLAY_FILE, path);
    return name && !lstrcmpiA(name, path);
}

static bool StageReplay(const wchar_t* source, char* path)
{
    // 原生 CCFile 只支持 ANSI 路径。单独的副本保留用户的 Unicode 档名。
    char dir[MAX_PATH];
    wchar_t temp[MAX_PATH];
    if (!Path(dir, "") || !GetTempFileNameA(dir, "PLY", 0, path)) return false;
    if (MultiByteToWideChar(CP_ACP, 0, path, -1, temp, MAX_PATH) && CopyFileW(source, temp, FALSE)) return true;
    DeleteFileA(path);
    path[0] = 0;
    return false;
}

static void CloseEngineFile()
{
    using Close = void (__attribute__((thiscall)) *)(void*);
    ((Close)ADDR_REPLAY_CLOSE)((void*)ADDR_REPLAY_FILE);
}

static void FinishRecording()
{
    s_Attempted = false;
    s_FrameBytes = 0;
    if (s_File) CloseHandle(s_File);
    s_File = NULL;
    if (!s_Recording[0]) return;
    if (GetTickCount64() - s_RecordStarted < (ULONGLONG)Replay_MinSeconds() * 1000)
    {
        DeleteFileA(s_Recording);
        s_Recording[0] = 0;
        LogLine("replay: discarded short recording");
        return;
    }

    HANDLE file = CreateFileA(s_Recording, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    bool valid = false;
    if (file != INVALID_HANDLE_VALUE)
    {
        unsigned frames;
        DWORD written;
        valid = Inspect(file, &s_Metadata, &frames, true, &s_RecordingSave) &&
                SetFilePointer(file, 0, NULL, FILE_END) != INVALID_SET_FILE_POINTER;
        if (valid && s_Metadata.magic == kSaveMagic)
            valid = WriteFile(file, &s_RecordingSave, sizeof(s_RecordingSave), &written, NULL) && written == sizeof(s_RecordingSave);
        valid = valid && WriteFile(file, &s_Metadata, sizeof(Footer), &written, NULL) && written == sizeof(Footer);
        CloseHandle(file);
    }
    if (valid)
    {
        SYSTEMTIME now;
        wchar_t name[REPLAY_NAME_CAP], path[MAX_PATH], temp[MAX_PATH];
        GetLocalTime(&now);
        const DWORD size = s_WrittenBytes + sizeof(Footer) + (s_Metadata.magic == kSaveMagic ? sizeof(SaveReference) : 0);
        wchar_t label[80];
        wsprintfW(label, L"%s %02u-%02u %02u-%02u-%02u",
                  s_Title, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
        valid = false;
        if (MultiByteToWideChar(CP_ACP, 0, s_Recording, -1, temp, MAX_PATH))
        {
            for (unsigned i = 1; i <= 99; ++i)
            {
                if (i == 1) wsprintfW(name, L"%s %u B.mor", label, size);
                else wsprintfW(name, L"%s (%u) %u B.mor", label, i, size);
                valid = WidePath(path, name) && MoveFileW(temp, path);
                if (valid || GetLastError() != ERROR_ALREADY_EXISTS) break;
            }
        }
    }
    LogLine(valid ? "replay: recording saved" : "replay: finalization failed; kept temporary file");
    s_Recording[0] = 0;
}

static bool WriteCapture(const void* data, DWORD size)
{
    DWORD written;
    return WriteFile(s_File, data, size, &written, NULL) && written == size;
}

static void StartRecording(DWORD frame)
{
    s_Attempted = true;
    char dir[MAX_PATH];
    if (!Path(dir, "") || lstrlenA(dir) > MAX_PATH - 15 ||
        (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) ||
        !GetTempFileNameA(dir, "MOR", 0, s_Recording))
    {
        LogLine("replay: cannot create recording path");
        return;
    }
    HANDLE file = CreateFileA(s_Recording, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    const BYTE* scenario = Scenario();
    int mode = *(int*)ADDR_GAMEMODE;
    int campaign = *(const int*)(scenario + 0x34CC);
    const BYTE* name = scenario + 0x125C;
    const DWORD difficulty = ((const DWORD*)ADDR_REPLAY_OPTIONS)[1];
    bool native = mode == 0 && !s_FromSave && !frame && difficulty <= 2 &&
                  campaign >= 0 && campaign < *(int*)ADDR_REPLAY_CAMPAIGN_COUNT;
    bool saved = Offline() && s_FromSave && s_LoadedSave.bytes && frame == s_LoadedFrame;
    s_RecordingSave = s_LoadedSave;
    s_Metadata = { native ? kMagic : saved ? kSaveMagic : kCaptureMagic, native ? campaign : mode,
                   { native ? difficulty : frame, native ? 2u - difficulty : 0u }, s_InitialSpecial, 0 };

    DWORD* header = (DWORD*)s_Data;
    header[0] = *(DWORD*)ADDR_REPLAY_BUILD_LEVEL;
    header[1] = *(DWORD*)ADDR_REPLAY_SEED;
    header[2] = *(const DWORD*)(scenario + 0x1254);
    for (unsigned i = 0; i < 260; ++i) s_Data[12 + i] = name[i];
    header[68] = *(DWORD*)ADDR_REPLAY_CUSTOM_SEED;
    header[69] = s_InitialSpecial;
    // 播放时仅使用难度，不将本机网络/界面设置写入录像。
    for (unsigned i = 70; i < kHeaderBytes / 4; ++i) header[i] = 0;
    header[71] = difficulty;
    header[72] = ((const DWORD*)ADDR_REPLAY_OPTIONS)[2];

    if (file != INVALID_HANDLE_VALUE)
    {
        s_File = file;
        if (WriteCapture(header, kHeaderBytes))
        {
            ReplayTitle(scenario);
            s_RecordStarted = GetTickCount64();
            s_NextFrame = frame;
            s_WrittenBytes = kHeaderBytes;
            char log[100];
            wsprintfA(log, "replay: recording started mode=%d frame=%u campaign=%d", mode, frame, campaign);
            LogLine(log);
            return;
        }
        CloseHandle(s_File);
        s_File = NULL;
    }
    DeleteFileA(s_Recording);
    s_Recording[0] = 0;
    LogLine("replay: cannot write recording header");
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
    s_ViewKeyDown = s_Dragging = s_ViewRedraw = s_DrawGlobal = false;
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
    s_ObserverObject = NULL;
    s_ObserverLeftDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    s_ObserverRightDown = s_ObserverPanelDrag = false;
    if (!enabled) RestoreObserverPanel();
    if (s_PlayFrames)
    {
        *(BYTE*)ADDR_SB_NEEDBG = 1;
        *(BYTE*)ADDR_SB_REDRAW = 1;
    }
}

int Replay_List(wchar_t (*names)[REPLAY_NAME_CAP])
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
    return count;
}

bool Replay_CanPlay()
{
    return Offline() && *(BYTE*)ADDR_SCEN_STARTED && !(Flags() & kPlay) && !s_Requested[0];
}

bool Replay_IsCaptureOnly(const wchar_t* name)
{
    wchar_t path[MAX_PATH];
    if (!IsName(name) || !WidePath(path, name)) return false;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD magic = 0, read;
    bool captureOnly = SetFilePointer(file, -(LONG)sizeof(Footer), NULL, FILE_END) != INVALID_SET_FILE_POINTER &&
                       ReadFile(file, &magic, sizeof(magic), &read, NULL) && read == sizeof(magic) && magic == kCaptureMagic;
    CloseHandle(file);
    return captureOnly;
}

bool Replay_Request(const wchar_t* name)
{
    s_SaveUnavailable = false;
    Footer footer;
    SaveReference save;
    unsigned frames;
    wchar_t path[MAX_PATH], staged[MAX_PATH];
    if (!Replay_CanPlay() || !IsName(name) || !WidePath(path, name) || !StageReplay(path, s_Requested)) return false;
    // 与原版「中止任务」共用 Queue_Exit，走标准 EXIT 事件。
    using QueueExit = bool (__attribute__((cdecl)) *)();
    bool valid = MultiByteToWideChar(CP_ACP, 0, s_Requested, -1, staged, MAX_PATH) &&
                 ReadReplay(staged, &footer, &frames, &save);
    if (valid && footer.magic == kSaveMagic) s_SaveUnavailable = !SaveMatches(save);
    if (!valid || s_SaveUnavailable || !((QueueExit)ADDR_REPLAY_QUEUE_EXIT)())
    {
        DeleteFileA(s_Requested);
        s_Requested[0] = 0;
        return false;
    }
    LogLine("replay: playback requested");
    return true;
}

bool Replay_SaveUnavailable() { return s_SaveUnavailable; }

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
    unsigned frames;
    SaveReference save;
    wchar_t staged[MAX_PATH];
    if (Offline() && !Flags() && MultiByteToWideChar(CP_ACP, 0, s_Requested, -1, staged, MAX_PATH) &&
        ReadReplay(staged, &s_Metadata, &frames, &save) && SetEngineFile(s_Requested))
    {
        // ESI 是回到主菜单的 selection。
        *(DWORD*)((char*)regs + REG_OFF_ESI) = 0x12;
        for (unsigned i = 0; i < sizeof(s_OldOptions) / sizeof(s_OldOptions[0]); ++i)
            s_OldOptions[i] = ((unsigned*)ADDR_REPLAY_OPTIONS)[i];
        s_OldSpecial = *(unsigned*)ADDR_REPLAY_SPECIAL;
        s_OldBuildLevel = *(unsigned*)ADDR_REPLAY_BUILD_LEVEL;
        s_PlayFrames = frames;
        s_PlayFirstFrame = s_Metadata.magic == kSaveMagic ? s_Metadata.difficulty[0] : 0;
        s_ObserverLeftDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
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
            const char* fileName = save.path;
            if (HasSaveDirectory(fileName, lstrlenA(fileName))) fileName += sizeof(kSaveDirectory) - 1;
            s_SaveUnavailable = !SaveMatches(save);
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
        *(int*)ADDR_GAMEMODE = 0;
        Flags() |= kPlay;
        LogLine("replay: starting playback");
    }
    else
    {
        LogLine("replay: playback file unavailable");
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

// 主循环到达录像尾部时走常规会话收尾，不让引擎把尾部元数据读成帧。
REPLAY_HOOK(Replay_Frame)
{
    (void)regs;
    DWORD frame = *(DWORD*)ADDR_FRAME;
    if (s_PlayFrames && (frame < s_PlayFirstFrame || frame - s_PlayFirstFrame >= s_PlayFrames))
    {
        *(BYTE*)ADDR_ISACTIVE = 0;
        return 0x55D859u;
    }
    void* tactical = *(void**)ADDR_TACTICAL;
    if ((Flags() & kPlay) || !*(BYTE*)ADDR_SCEN_STARTED || !Scenario() || !tactical) return 0;
    if (s_File && frame < s_NextFrame && frame != s_Frame) FinishRecording();
    if (!s_Attempted && Replay_AutoRecord()) StartRecording(frame);
    if (!s_File || frame != s_NextFrame) return 0;

    DWORD* data = (DWORD*)s_Data;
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
    s_FrameBytes = end * sizeof(DWORD);
    return 0;
}

// Execute_DoList: 联机等待/合并完成后，只拷贝当前帧尚未执行的标准事件。
REPLAY_HOOK(Replay_CaptureEvents)
{
    (void)regs;
    if (!s_FrameBytes || s_Frame != *(DWORD*)ADDR_FRAME) return 0;
    DWORD* count = (DWORD*)(s_Data + s_FrameBytes - sizeof(DWORD));
    const DWORD queued = *(DWORD*)ADDR_DO_COUNT;
    if (queued > DO_CAP) return 0;
    DWORD head = *(DWORD*)ADDR_REPLAY_DO_HEAD;
    for (DWORD i = 0; i < queued; ++i)
    {
        const BYTE* event = (const BYTE*)(ADDR_DO_BUF + ((head + i) & DO_MASK) * EVT_SIZE);
        if ((event[1] & 1) || Read32(event + 3) != s_Frame) continue;
        if (*count == DO_CAP) break;
        BYTE* dest = s_Data + s_FrameBytes + (*count)++ * EVT_SIZE;
        for (unsigned j = 0; j < EVT_SIZE; ++j) dest[j] = event[j];
    }
    return 0;
}

REPLAY_HOOK(Replay_WriteFrame)
{
    (void)regs;
    if (!s_FrameBytes) return 0;
    DWORD events = Read32(s_Data + s_FrameBytes - sizeof(DWORD));
    DWORD bytes = s_FrameBytes + events * EVT_SIZE;
    if (bytes > kMaxBytes - sizeof(Footer) - sizeof(SaveReference) - s_WrittenBytes)
    {
        FinishRecording();
        s_Attempted = true;
        LogLine("replay: recording stopped at size limit");
        return 0;
    }
    if (WriteCapture(s_Data, bytes)) s_WrittenBytes += bytes;
    else
    {
        CloseHandle(s_File);
        s_File = NULL;
        s_Recording[0] = 0;
        LogLine("replay: frame write failed; kept temporary file");
    }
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

REPLAY_HOOK(Replay_CampaignCRC)
{
    // 原生 Queue_Playback 计算联机 CRC 会消耗场景 RNG，单机 Queue_AI_Normal 不会。
    if (!s_PlayFrames || !Offline()) return 0;
    *(DWORD*)((char*)regs + REG_OFF_ECX) = *(DWORD*)ADDR_FRAME;
    return 0x64737Fu;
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
        if (s_SaveUnavailable)
            message = Lang_IsChinese() ? L"录像所用的原始存档已丢失或内容发生变化。" :
                                        L"The original save used by this replay is missing or has changed.";
        MessageBoxW(NULL, message, L"MOExperience", MB_OK | MB_ICONWARNING);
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
    return 0;
}

// 播放仍读取每帧的录制镜头；全局视角仅替换传给本地渲染器的位置。
REPLAY_HOOK(Replay_Camera)
{
    if (!s_PlayFrames) return 0;
    auto* tactical = *(BYTE**)ADDR_TACTICAL;
    if (!tactical) return 0;
    bool focused = GtGameFocused();
    bool toggle = focused && (GetAsyncKeyState(VK_F8) & 0x8000);
    if (toggle && !s_ViewKeyDown) Replay_SetGlobalView(!Replay_GlobalView());
    s_ViewKeyDown = toggle;
    if (!Replay_GlobalView()) return 0;

    const bool right = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    if (!right) s_ObserverPanelDrag = false;
    if (PollObserverSelection(tactical, focused, right)) s_ObserverPanelDrag = true;
    int x, y;
    const RECT* view = (const RECT*)ADDR_VIEWBOUNDS; // 引擎布局为 X、Y、宽、高。
    bool held = focused && right && !s_ObserverPanelDrag &&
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
        }
        if (s_Dragging)
        {
            using ScrollCoast = void (__attribute__((thiscall)) *)(void*, const POINT*);
            ((ScrollCoast)ADDR_REPLAY_SCROLL_COAST)(display, &mouse);
        }
    }
    else EndCameraDrag();
    // 原生播放不运行 Tactical::AI；由既有 Set_Tactical_Position 提交滚动目标。
    if (*(DWORD*)ADDR_FRAME != s_PlayFirstFrame)
        *(POINT*)(*(DWORD*)((char*)regs + REG_OFF_ESP) + 0x10) = *(const POINT*)(tactical + OFF_TACTICAL_DESIRED_POS);
    return 0;
}

REPLAY_HOOK(Replay_RenderStart)
{
    if (!s_PlayFrames || s_LoadingPlayback) return 0;
    s_DrawGlobal = Replay_GlobalView();
    if (s_DrawGlobal) Replay_ObserverTarget();
    auto* args = (DWORD*)*(DWORD*)((char*)regs + REG_OFF_ESP);
    // 退出全局视角时重建缓存的地形面，恢复当前帧原有的黑幕。
    if (s_ViewRedraw && (args[3] == 1 || args[3] == 3))
    {
        args[2] = 1;
        s_ViewRedraw = false;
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
    (void)regs;
    return s_PlayFrames && !s_LoadingPlayback && Replay_GlobalView() ? 0x653B35u : 0;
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
