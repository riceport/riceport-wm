#pragma once

#include <windows.h>

namespace qs::windows::dwmclip::backdrop {

struct Api {
    const BYTE* module = nullptr;
    DWORD moduleSize = 0;
    void* desktopManagerSlot = nullptr;
    CRITICAL_SECTION* dwmLock = nullptr;
    void* createFromSharedHandle = nullptr;
    void* insertRelative = nullptr;
    void* removeFromCollection = nullptr;
    void* setOpacity = nullptr;
    void* updateOpacity = nullptr;
    void* setClip = nullptr;
    const void* borderVftable = nullptr;
    HANDLE* ownerProcess = nullptr;
    void* setOffset = nullptr;
};

bool supported();
void configure(const Api& api);
void update(void* topLevel, HWND hwnd, float radius);
void alphaUpdated(void* topLevel);
void offsetUpdated(void* topLevel);
void forget(void* topLevel);
void clear();

} // namespace qs::windows::dwmclip::backdrop
