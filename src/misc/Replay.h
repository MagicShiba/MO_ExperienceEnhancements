#pragma once

enum { REPLAY_LIST_CAP = 64, REPLAY_NAME_CAP = 128 };

int Replay_List(wchar_t (*names)[REPLAY_NAME_CAP]);
bool Replay_CanPlay();
bool Replay_IsCaptureOnly(const wchar_t* name);
bool Replay_Request(const wchar_t* name);
bool Replay_AutoRecord();
void Replay_SetAutoRecord(bool enabled);
int Replay_MinSeconds();
void Replay_SetMinSeconds(int seconds);
bool Replay_GlobalView();
void Replay_SetGlobalView(bool enabled);
bool Replay_SaveUnavailable();
void Replay_OnLoad(const char* path);
bool Replay_ObserverViewActive();
void* Replay_ObserverTarget();
