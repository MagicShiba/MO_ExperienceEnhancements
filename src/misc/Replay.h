#pragma once

enum { REPLAY_LIST_CAP = 64, REPLAY_NAME_CAP = 128 };

enum {
    REPLAY_STATE_OK = 0,
    REPLAY_STATE_ARCHIVED,
    REPLAY_STATE_SAVE_UNAVAILABLE,
    REPLAY_STATE_MAP_UNAVAILABLE,
    REPLAY_STATE_INVALID
};

int Replay_List(wchar_t (*names)[REPLAY_NAME_CAP], unsigned char* states);
bool Replay_CanPlay();
bool Replay_Request(const wchar_t* name);
bool Replay_Delete(const wchar_t* name);
bool Replay_AutoRecord();
void Replay_SetAutoRecord(bool enabled);
int Replay_MinSeconds();
void Replay_SetMinSeconds(int seconds);
bool Replay_GlobalView();
void Replay_SetGlobalView(bool enabled);
bool Replay_SaveUnavailable();
bool Replay_MapUnavailable();
void Replay_OnLoad(const char* path);
bool Replay_ObserverViewActive();
bool Replay_PlaybackActive();
void* Replay_ObserverTarget();
