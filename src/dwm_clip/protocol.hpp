#pragma once

#include <cstdint>
#include <cstddef>
#include <windows.h>

namespace qs::windows::dwmclip {

inline constexpr std::uint32_t MAGIC = 0x5250434c;
inline constexpr std::uint32_t VERSION = 11;
inline constexpr wchar_t READY_EVENT[] = L"Local\\RiceportNativeDwmClip";

inline constexpr DWORD FAIL_STAGE_MASK = 0xffff0000;
inline constexpr DWORD FAIL_SESSION = 0x52010000;
inline constexpr DWORD FAIL_OWNER = 0x52020000;
inline constexpr DWORD FAIL_READY_EVENT = 0x52030000;

enum SymbolIndex : std::size_t {
    GetWindowData,
    IsGhostWindow,
    UpdateWindowVisuals,
    SetClipRectangle,
    SetBorderParameters,
    GetRadiusFromCornerStyle,
    GetFloatCornerRadiusForCurrentStyle,
    CreateFromSharedHandle,
    InsertRelative,
    RemoveFromCollection,
    TopLevelDestructor,
    SourceConstantAlphaUpdated,
    VisualSetOpacity,
    VisualUpdateOpacity,
    VisualProxySetClip,
    TopLevelOffsetUpdated,
    VisualSetOffset,
    FirstDataSymbol,
    DesktopManagerInstance = FirstDataSymbol,
    DwmInstanceLock,
    WindowBorderVftable,
    SymbolCount
};

struct Configuration {
    std::uint32_t magic = MAGIC;
    std::uint32_t version = VERSION;
    std::uint32_t sessionId = 0;
    std::uint32_t ownerPid = 0;
    std::uint32_t udwmTimestamp = 0;
    std::uint32_t udwmImageSize = 0;
    std::uint32_t hwndOffset = 0;
    std::uint32_t symbolRvas[SymbolCount] {};
    std::uint32_t coreTimestamp = 0;
    std::uint32_t coreImageSize = 0;
    std::uint32_t backdropThrottleRva = 0;
    std::uint64_t ownerHandle = 0;
    std::uint64_t readyEventHandle = 0;
};

static_assert(sizeof(Configuration) == 136);

} // namespace qs::windows::dwmclip
