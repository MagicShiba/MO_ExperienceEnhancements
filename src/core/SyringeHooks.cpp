/* SyringeHooks.cpp - Syringe 内嵌钩子声明 (免 .dll.inj, 参考 AutoLoadDev 做法)。
 *
 * 原理 (见 AutoLoadDev/notes/HANDBOOK.md §1 与 old_NOTES.md §13):
 * PE 段名必须恰好是 ".syhks00" (8 字节精确匹配), 16 字节一条
 *   { hookAddr, hookSize, 导出函数名字符串指针, 0 }。
 * Syringe 枚举段内条目, 按名字 GetProcAddress 后挂钩, 不再需要
 * dist/MOExperience.dll.inj 与游戏目录的 MOExperience.dll.inj。
 * 名称指针是绝对 VA, 需要重定位项 (GCC 默认自带 .reloc 覆盖)。
 *
 * 双源同步铁律: 本表与 dist/MOExperience.dll.inj 内容必须一致
 * (地址/长度/导出名三者逐行对应, 顺序也保持一致)。
 * 改任何钩子时两处一起改, 改完跑 tools/hook-rel-audit.py
 * (它现在同时校验本表与 .inj 是否一致, 见该脚本尾部)。
 * 游戏目录只放 MOExperience.dll, 不得再放 MOExperience.dll.inj,
 * 否则同一钩子被声明两次 (AutoLoadDev 同款教训)。
 *
 * SyringeHandshake 导出: 仅做结构自校验 + 回填提示串, 不做 exeCRC
 * 把关 (重打包变体 CRC 不同但映像一致, 见 AutoLoadDev 注释)。
 * 它在 Syringe.exe 进程里被调用 (DLL 被 LoadLibrary 进 Syringe 做握手),
 * 所以函数体内禁止碰任何引擎地址, 只填消息即返回。
 */

#include <windows.h>
#include "MOEVersion.h"   /* MOE_VERSION (握手提示串用) */

/* ---------------- 内嵌钩子表 ---------------- */

struct SyHookDecl
{
    unsigned int addr;
    unsigned int size;
    const char* name;
    unsigned int pad;
};

#define SYHOOK(a, s, n) { (a), (s), (n), 0u }

/* 与 dist/MOExperience.dll.inj 逐行对应, 顺序一致。 */
static SyHookDecl g_syHooks[] __attribute__((section(".syhks00"), used, aligned(16))) =
{
    SYHOOK(0x5D3BA0u, 6u, "MsgText_AddMessageHook"),
    SYHOOK(0x5D49A0u, 6u, "MOExperience_MsgListEntry"),
    SYHOOK(0x5D49B4u, 3u, "ChatEdit_HideNative"),
    SYHOOK(0x5D4A94u, 7u, "MOExperience_MessageDrawHook"),
    SYHOOK(0x777998u, 6u, "MOExperience_WheelHook"),
    SYHOOK(0x533F50u, 5u, "MOExperience_SidebarHook"),
    SYHOOK(0x55E477u, 5u, "ChatEdit_ChatSp1"),
    SYHOOK(0x55E62Fu, 6u, "ChatEdit_ChatSp2"),
    SYHOOK(0x55E693u, 6u, "ChatEdit_ChatSp3"),
    SYHOOK(0x55E746u, 5u, "ChatEdit_ChatSp4"),
    SYHOOK(0x732A85u, 7u, "TypeSelect_SetCtx"),
    SYHOOK(0x732B28u, 6u, "TypeSelect_SetCtx"),
    SYHOOK(0x465D40u, 6u, "TypeSelect_BuildingGate"),
    SYHOOK(0x732C20u, 8u, "TypeSelect_Clear"),
    SYHOOK(0x6AB689u, 5u, "BQ_QueueClick"),
    SYHOOK(0x6AB0C1u, 6u, "BQ_PausePeel"),
    SYHOOK(0x6AB197u, 8u, "BQ_CancelPeel"),
    SYHOOK(0x6AAE44u, 6u, "BQ_DarkDispatchPeel"),
    SYHOOK(0x6AB6CEu, 10u, "BQ_FreeShift"),
    SYHOOK(0x6A9C86u, 5u, "BQ_ShowCount"),
    SYHOOK(0x6A9C6Cu, 6u, "BQ_DrawNullFac"),
    SYHOOK(0x6A93D9u, 5u, "ToolTip_Extend"),
    SYHOOK(0x478FDCu, 5u, "ToolTip_Clamp"),
    SYHOOK(0x4346C0u, 5u, "ToolTip_AdvFix"),
    SYHOOK(0x478E30u, 7u, "UP_TipGate"),
    SYHOOK(0x692419u, 7u, "SWS_ClickGate"),
    SYHOOK(0x692406u, 6u, "FullMap_RadarClickGate"),
    SYHOOK(0x692FDCu, 8u, "FullMap_MapHoverGate"),
    SYHOOK(0x653865u, 6u, "FullMap_RadarHoverGate"),
    SYHOOK(0x6D06D2u, 5u, "FullMap_TopHoverGate"),
    SYHOOK(0x692361u, 6u, "UP_ClickGate"),
    SYHOOK(0x55DEE0u, 5u, "UP_KeyGate"),
    SYHOOK(0x536FA0u, 7u, "RepairAll_HotKey"),
    SYHOOK(0x6A78D9u, 6u, "RepairAll_Button"),
    SYHOOK(0x55D360u, 5u, "PV_MainGate"),
    SYHOOK(0x4F4328u, 6u, "PV_InputGate"),
    SYHOOK(0x55D79Eu, 6u, "GameSpeed_TickHook"),
    SYHOOK(0x55E3B5u, 5u, "GameSpeed_EngSettleHook"),
    SYHOOK(0x69234Bu, 5u, "MsgText_RadarClickGate"),
    SYHOOK(0x44377Eu, 6u, "RallyPath_GateHook"),
    SYHOOK(0x443C81u, 7u, "RallyPath_ExitHook"),
    SYHOOK(0x4D77BDu, 6u, "NoApproach_Hook"),
    SYHOOK(0x4AC310u, 6u, "PiP_LeftDownGate"),
    SYHOOK(0x4AB9B0u, 6u, "PiP_LeftUpGate"),
    SYHOOK(0x6DA180u, 6u, "PiP_BandGate"),
    SYHOOK(0x4F1140u, 5u, "EscMenu_OnShow"),
    SYHOOK(0x622396u, 6u, "EscMenu_OnPaintSurface"),
    SYHOOK(0x52DB33u, 7u, "Replay_SelectGame"),
    SYHOOK(0x683B0Au, 6u, "Replay_ScenarioStart"),
    SYHOOK(0x52E737u, 5u, "Replay_PlayStart"),
    SYHOOK(0x52E878u, 7u, "Replay_RecordStart"),
    SYHOOK(0x52DC40u, 6u, "Replay_StartFailed"),
    SYHOOK(0x52E752u, 5u, "Replay_StartFailed"),
    SYHOOK(0x55D901u, 9u, "Replay_Frame"),
    SYHOOK(0x64C63Du, 7u, "Replay_CaptureEvents"),
    SYHOOK(0x55DE4Fu, 5u, "Replay_WriteFrame"),
    SYHOOK(0x55D059u, 5u, "Replay_Outcome"),
    SYHOOK(0x55DBCDu, 6u, "Replay_SkipAutosave"),
    SYHOOK(0x647274u, 6u, "Replay_QueueAI"),
    SYHOOK(0x55D878u, 6u, "Replay_Input"),
    SYHOOK(0x421EA0u, 6u, "Replay_ClickMarker"),
    SYHOOK(0x55E001u, 5u, "Replay_KeyboardCommand"),
    SYHOOK(0x6471A0u, 8u, "Replay_QueueExit"),
    SYHOOK(0x77786Bu, 5u, "Replay_WindowClose"),
    SYHOOK(0x687F3Fu, 7u, "Replay_SkirmishAssignmentInputs"),
    SYHOOK(0x68AD04u, 6u, "Replay_AssignHousesSkirmish"),
    SYHOOK(0x48CF21u, 5u, "Replay_CloseSession"),
    SYHOOK(0x48CFA4u, 6u, "Replay_NextSession"),
    SYHOOK(0x6BE1C0u, 8u, "Replay_Shutdown"),
    SYHOOK(0x55DA73u, 6u, "Replay_Camera"),
    SYHOOK(0x6D3D10u, 6u, "Replay_RenderStart"),
    SYHOOK(0x6D4B3Eu, 10u, "Replay_RenderEnd"),
    SYHOOK(0x6D8718u, 6u, "Replay_ShroudLevel"),
    SYHOOK(0x6D3470u, 8u, "Replay_FoggedObjects"),
    SYHOOK(0x6D9985u, 6u, "Replay_FoggedBuilding"),
    SYHOOK(0x653B23u, 9u, "Replay_RadarShroud"),
    SYHOOK(0x655D54u, 7u, "Replay_RadarCellShroud"),
    SYHOOK(0x6A9549u, 7u, "Replay_ObserverCards"),
    SYHOOK(0x6A95A3u, 6u, "Replay_ObserverSidebar"),
    SYHOOK(0x6DA3FFu, 6u, "Replay_ObserverPick"),
    SYHOOK(0x6F5390u, 6u, "Replay_ObserverSelection"),
    SYHOOK(0x6FC00Bu, 5u, "Replay_SelectVoice"),
    SYHOOK(0x6F6846u, 6u, "Replay_ObserverHealthBracket"),
    SYHOOK(0x6F6790u, 10u, "Replay_ObserverBuildingPips"),
    SYHOOK(0x6F6A6Au, 10u, "Replay_ObserverUnitPips"),
    SYHOOK(0x55DDA0u, 5u, "PlayerColor_TickHook"),
    SYHOOK(0x6DD8B0u, 6u, "TAction_UISkin"),
    SYHOOK(0x6D528Au, 6u, "PlacementPreview_DrawHook"),
    SYHOOK(0x4C7462u, 5u, "SU_EventRecord"),
    SYHOOK(0x73D8B7u, 6u, "SU_StateEntry"),
    SYHOOK(0x73D8CDu, 5u, "SU_PopOne"),
    SYHOOK(0x4580A9u, 6u, "SU_BldLoop"),
    SYHOOK(0x4581A4u, 5u, "SU_BldTail"),
    SYHOOK(0x44D8D3u, 5u, "SU_AbsorbPop"),
    SYHOOK(0x67CF42u, 6u, "SaveShot_SaveBegin"),
    SYHOOK(0x67D2F1u, 5u, "SaveShot_SaveEnd"),
    SYHOOK(0x47F939u, 6u, "OreLight_Slope"),
    SYHOOK(0x47FA3Du, 5u, "OreLight_Flat"),
    /* 光照变更源头: 两处 call UpdateCellLighting 调用点, 见 LightConvFix.cpp */
    SYHOOK(0x53ADDBu, 5u, "LightConv_Recalc"),
    SYHOOK(0x55B4C6u, 5u, "LightConv_Step"),
    /* 场景/读档就绪: 引擎把 0xA8ED5C 置 1 的两条指令 (新开局/读档各一条),
     * 只置标志, 见 LightingPreset.cpp */
    SYHOOK(0x67E6C4u, 6u, "Lighting_LoadReadyHook"),
    SYHOOK(0x683E75u, 7u, "Lighting_ScenStartHook"),
    /* 音频初始化与设备重建, 见 AudioCapacity.cpp。 */
    SYHOOK(0x406C2Cu, 5u, "AudioCapacity_VoiceInit"),
    SYHOOK(0x406E41u, 5u, "AudioCapacity_VoiceReinit"),
    SYHOOK(0x403F33u, 5u, "AudioCapacity_Cache"),
    /* C 键只让选中单位欢呼 (单机), 见 CheerSelect.cpp 与 notes/欢呼.md。 */
    SYHOOK(0x730F30u, 8u, "CheerSelect_Hook"),
    /* 战败评估段入口 (AcceptDefeat 里的 MPlayer_Defeated): 观战者跳过胜/负旗,
     * 否则任何 AI 出局都会给观战房落 Flag_To_Lose, 90 帧后对局结束。
     * 见 Observer.cpp 与 notes/观战.md §8。 */
    SYHOOK(0x4FC3E6u, 6u, "Observer_DefeatEvalHook"),
    /* 心控单位的"单位损失"提示: 雷达事件 + 紧跟的 EVA, 见 MCLoss.cpp。 */
    SYHOOK(0x65FA70u, 6u, "MCLoss_CreateHook"),
    SYHOOK(0x752480u, 5u, "MCLoss_VoiceHook"),
};

/* ---------------- Syringe 握手 ---------------- */

struct SyringeHandshakeInfo
{
    int cbSize;
    int num_hooks;
    unsigned int checksum;
    DWORD exeFilesize;
    DWORD exeTimestamp;
    unsigned int exeCRC;
    int cchMessage;
    char* Message;
};

extern "C" __declspec(dllexport) HRESULT __cdecl SyringeHandshake(SyringeHandshakeInfo* pInfo)
{
    /* "MOExperience " + 版本 + " (embedded hooks)" 手工拼接 (无 CRT)。 */
    static const char kHead[] = "MOExperience ";
    static const char kTail[] = " (embedded hooks, no .inj needed)";
    const char* ver = MOE_VERSION;
    int i = 0, k;
    if (!pInfo || pInfo->cbSize < (int)sizeof(SyringeHandshakeInfo))
        return E_FAIL;
    if (pInfo->Message && pInfo->cchMessage > 0)
    {
        for (k = 0; kHead[k] && i < pInfo->cchMessage - 1; k++)
            pInfo->Message[i++] = kHead[k];
        for (k = 0; ver[k] && i < pInfo->cchMessage - 1; k++)
            pInfo->Message[i++] = ver[k];
        for (k = 0; kTail[k] && i < pInfo->cchMessage - 1; k++)
            pInfo->Message[i++] = kTail[k];
        pInfo->Message[i] = '\0';
    }
    return S_OK;
}
