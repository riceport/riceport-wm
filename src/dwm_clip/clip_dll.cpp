#include "protocol.hpp"
#include "backdrop.hpp"
#include "geometry.hpp"
#include "hwnd_offset.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <unordered_map>

#include <MinHook.h>

using namespace qs::windows::dwmclip;

namespace {

using GetWindowDataFn = void* (*)(void*);
using UpdateWindowVisualsFn = long (*)(void*);
using SetClipRectangleFn = void (*)(void*, void*, const RECT&);
using RadiusFn = float (*)(void*);
using DestructorFn = void (*)(void*);
using AlphaUpdatedFn = void (*)(void*);
using OffsetUpdatedFn = void (*)(void*);

struct ColorValue { float r, g, b, a; };
using SetBorderParametersFn = long (*)(void*, const RECT&, float, int,
                                       const ColorValue&, int, int);

GetWindowDataFn getWindowDataOriginal = nullptr;
UpdateWindowVisualsFn updateWindowVisualsOriginal = nullptr;
SetClipRectangleFn setClipRectangleOriginal = nullptr;
SetBorderParametersFn setBorderParametersOriginal = nullptr;
RadiusFn getRadiusFromStyleOriginal = nullptr;
RadiusFn getFloatRadiusOriginal = nullptr;
DestructorFn topLevelDestructorOriginal = nullptr;
AlphaUpdatedFn alphaUpdatedOriginal = nullptr;
OffsetUpdatedFn offsetUpdatedOriginal = nullptr;
bool backdrops = false;
volatile ULONGLONG* backdropThrottle = nullptr;
ULONGLONG backdropThrottleOriginal = 0;

std::atomic_bool active = false;
HANDLE ownerProcess = nullptr;
HANDLE decorationsMapping = nullptr;
HANDLE readyEvent = nullptr;
std::atomic<const volatile LONG*> decorations = nullptr;
SRWLOCK stateLock = SRWLOCK_INIT;
SRWLOCK borderLock = SRWLOCK_INIT;
std::unordered_map<void*, HWND> borderOwners;
std::size_t hwndOffset = SIZE_MAX;
thread_local void* updatingVisual = nullptr;
thread_local unsigned int radiusDepth = 0;

struct ScopedHandle {
    HANDLE value = nullptr;
    explicit ScopedHandle(HANDLE handle): value(handle) {}
    ~ScopedHandle() { if (value) CloseHandle(value); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    HANDLE release() { const auto h = value; value = nullptr; return h; }
};

bool ownerAlive() {
    if (!active.load(std::memory_order_acquire)) return false;
    AcquireSRWLockShared(&stateLock);
    const bool alive = ownerProcess && WaitForSingleObject(ownerProcess, 0) == WAIT_TIMEOUT;
    if (!alive && readyEvent) ResetEvent(readyEvent);
    ReleaseSRWLockShared(&stateLock);
    return alive;
}

bool ensureDecorations() {
    if (decorations.load(std::memory_order_acquire)) return true;
    AcquireSRWLockExclusive(&stateLock);
    if (!decorations.load(std::memory_order_relaxed)) {
        if (!decorationsMapping)
            decorationsMapping = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\RiceportDecorations");
        if (decorationsMapping) {
            auto* view = static_cast<const volatile LONG*>(
                MapViewOfFile(decorationsMapping, FILE_MAP_READ, 0, 0, 2 * sizeof(LONG)));
            decorations.store(view, std::memory_order_release);
        }
    }
    const bool ready = decorations.load(std::memory_order_acquire) != nullptr;
    ReleaseSRWLockExclusive(&stateLock);
    return ready;
}

LONG radiusOverride() {
    if (!ownerAlive() || !ensureDecorations()) return 0;
    return decorations.load(std::memory_order_acquire)[0];
}
bool bordersOff() {
    if (!ownerAlive() || !ensureDecorations()) return false;
    return decorations.load(std::memory_order_acquire)[1] != 0;
}

HWND readHwnd(const void* data) {
    if (!data || hwndOffset == SIZE_MAX) return nullptr;
    __try {
        return *reinterpret_cast<HWND const*>(static_cast<const BYTE*>(data) + hwndOffset);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

HWND fromTopLevel(void* topLevel) {
    if (!topLevel || !getWindowDataOriginal) return nullptr;
    auto* hwnd = readHwnd(getWindowDataOriginal(topLevel));
    return IsWindow(hwnd) ? hwnd : nullptr;
}

float getFloatRadiusHook(void* self);

long updateWindowVisualsHook(void* self) {
    auto* old = updatingVisual;
    updatingVisual = self;
    const auto result = updateWindowVisualsOriginal(self);
    updatingVisual = old;
    if (backdrops && ownerAlive()) qs::windows::dwmclip::backdrop::update(self, fromTopLevel(self), getFloatRadiusHook(self));
    return result;
}

void alphaUpdatedHook(void* self) {
    alphaUpdatedOriginal(self);
    if (backdrops && ownerAlive()) qs::windows::dwmclip::backdrop::alphaUpdated(self);
}

void offsetUpdatedHook(void* self) {
    offsetUpdatedOriginal(self);
    if (backdrops && ownerAlive()) qs::windows::dwmclip::backdrop::offsetUpdated(self);
}

void topLevelDestructorHook(void* self) {
    if (backdrops) qs::windows::dwmclip::backdrop::forget(self);
    topLevelDestructorOriginal(self);
}

long setBorderParametersHook(void* self, const RECT& rect, float radius, int dpi,
                             const ColorValue& color, int style, int shadow) {
    if (!bordersOff())
        return setBorderParametersOriginal(self, rect, radius, dpi, color, style, shadow);
    auto hidden = color;
    hidden.a = 0.0f;
    return setBorderParametersOriginal(self, rect, radius, dpi, hidden, style, shadow);
}

float getRadiusFromStyleHook(void* self) {
    const float original = getRadiusFromStyleOriginal(self);
    return radiusDepth ? original : customRadius(original, radiusOverride());
}

float getFloatRadiusHook(void* self) {
    ++radiusDepth;
    const float original = getFloatRadiusOriginal(self);
    --radiusDepth;
    return customRadius(original, radiusOverride());
}

void setClipRectangleHook(void* self, void* geometry, const RECT& rect) {
    if (!ownerAlive()) {
        setClipRectangleOriginal(self, geometry, rect);
        return;
    }

    HWND hwnd = fromTopLevel(updatingVisual);
    if (hwnd) {
        AcquireSRWLockExclusive(&borderLock);
        if (borderOwners.size() > 4096) borderOwners.clear();
        borderOwners[self] = hwnd;
        ReleaseSRWLockExclusive(&borderLock);
    } else {
        AcquireSRWLockShared(&borderLock);
        const auto found = borderOwners.find(self);
        if (found != borderOwners.end()) hwnd = found->second;
        ReleaseSRWLockShared(&borderLock);
        if (hwnd && !IsWindow(hwnd)) hwnd = nullptr;
    }

    if (!hwnd) {
        setClipRectangleOriginal(self, geometry, rect);
        return;
    }

    const auto tileWidth = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.tw")));
    const auto tileHeight = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.th")));
    const bool tiled = GetPropW(hwnd, L"qs.nomin") != nullptr;
    const LONG trimRight = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.clipr")));
    const LONG trimBottom = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.clipb")));
    RECT window {};
    RECT clipped = rect;
    if (tiled && GetWindowRect(hwnd, &window))
        clipped = clipManagedTile(rect, tiled, window.right - window.left,
                                  window.bottom - window.top, tileWidth, tileHeight,
                                  trimRight, trimBottom);
    setClipRectangleOriginal(self, geometry, clipped);
}

volatile ULONGLONG* findBackdropThrottle(const Configuration& config) {
    if (!config.backdropThrottleRva) return nullptr;
    auto* core = reinterpret_cast<BYTE*>(GetModuleHandleW(L"dwmcore.dll"));
    if (!core) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(core);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(core + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.TimeDateStamp != config.coreTimestamp ||
        nt->OptionalHeader.SizeOfImage != config.coreImageSize ||
        config.backdropThrottleRva + sizeof(ULONGLONG) > config.coreImageSize)
        return nullptr;
    return reinterpret_cast<volatile ULONGLONG*>(core + config.backdropThrottleRva);
}

bool isDwmProcess() {
    wchar_t file[MAX_PATH] {};
    if (!GetModuleFileNameW(nullptr, file, MAX_PATH)) return false;
    const wchar_t* name = wcsrchr(file, L'\\');
    return name && _wcsicmp(name + 1, L"dwm.exe") == 0;
}

bool validExecutable(const BYTE* module, DWORD imageSize, std::uint32_t rva) {
    if (rva < 0x1000 || rva >= imageSize) return false;
    MEMORY_BASIC_INFORMATION memory {};
    if (!VirtualQuery(module + rva, &memory, sizeof(memory))) return false;
    const DWORD protection = memory.Protect & 0xff;
    return memory.State == MEM_COMMIT &&
           (protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
            protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY);
}

} // namespace

extern "C" __declspec(dllexport) DWORD WINAPI RiceportDwmClipStart(void* argument) {
    if (!isDwmProcess() || !argument) return ERROR_INVALID_PARAMETER;
    const auto config = *static_cast<const Configuration*>(argument);
    if (config.magic != MAGIC || config.version != VERSION || !config.ownerPid ||
        !config.ownerHandle || !config.readyEventHandle)
        return ERROR_INVALID_DATA;
    ScopedHandle owner(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(config.ownerHandle)));
    ScopedHandle event(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(config.readyEventHandle)));
    DWORD session = MAXDWORD;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session != config.sessionId)
        return FAIL_SESSION | (GetLastError() & 0xffff);

    auto* module = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"udwm.dll"));
    if (!module) return ERROR_MOD_NOT_FOUND;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return ERROR_BAD_EXE_FORMAT;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.TimeDateStamp != config.udwmTimestamp ||
        nt->OptionalHeader.SizeOfImage != config.udwmImageSize)
        return ERROR_REVISION_MISMATCH;
    for (std::size_t i = 0; i < FirstDataSymbol; ++i)
        if (!validExecutable(module, config.udwmImageSize, config.symbolRvas[i])) return ERROR_INVALID_ADDRESS;
    for (std::size_t i = FirstDataSymbol; i < SymbolCount; ++i)
        if (config.symbolRvas[i] < 0x1000 || config.symbolRvas[i] >= config.udwmImageSize) return ERROR_INVALID_ADDRESS;

    const DWORD ownerId = GetProcessId(owner.value);
    if (ownerId != config.ownerPid || WaitForSingleObject(owner.value, 0) != WAIT_TIMEOUT) {
        const auto error = ownerId == 0 ? GetLastError() : ERROR_INVALID_PARAMETER;
        return FAIL_OWNER | (error & 0xffff);
    }

    AcquireSRWLockExclusive(&stateLock);
    if (active.load()) {
        if (!SetEvent(event.value)) {
            const auto code = GetLastError();
            ReleaseSRWLockExclusive(&stateLock);
            return FAIL_READY_EVENT | (code & 0xffff);
        }
        if (ownerProcess) CloseHandle(ownerProcess);
        if (readyEvent) CloseHandle(readyEvent);
        ownerProcess = owner.release();
        readyEvent = event.release();
        ReleaseSRWLockExclusive(&stateLock);
        return ERROR_SUCCESS;
    }
    const auto* ghost = module + config.symbolRvas[IsGhostWindow];
    hwndOffset = detectHwndOffset(ghost);
    if (hwndOffset == SIZE_MAX || hwndOffset != config.hwndOffset) {
        ReleaseSRWLockExclusive(&stateLock);
        return ERROR_NOT_SUPPORTED;
    }

    if (!ResetEvent(event.value)) {
        const DWORD eventError = GetLastError();
        ReleaseSRWLockExclusive(&stateLock);
        return FAIL_READY_EVENT | ((eventError ? eventError : ERROR_ACCESS_DENIED) & 0xffff);
    }

    if (MH_Initialize() != MH_OK) {
        ReleaseSRWLockExclusive(&stateLock);
        return ERROR_GEN_FAILURE;
    }
    const auto hook = [&](SymbolIndex index, void* detour, void** original) {
        return MH_CreateHook(const_cast<BYTE*>(module) + config.symbolRvas[index], detour, original) == MH_OK;
    };
    getWindowDataOriginal = reinterpret_cast<GetWindowDataFn>(
        const_cast<BYTE*>(module) + config.symbolRvas[GetWindowData]);
    const bool installed =
        hook(UpdateWindowVisuals, reinterpret_cast<void*>(&updateWindowVisualsHook),
             reinterpret_cast<void**>(&updateWindowVisualsOriginal)) &&
        hook(SetClipRectangle, reinterpret_cast<void*>(&setClipRectangleHook),
             reinterpret_cast<void**>(&setClipRectangleOriginal)) &&
        hook(SetBorderParameters, reinterpret_cast<void*>(&setBorderParametersHook),
             reinterpret_cast<void**>(&setBorderParametersOriginal)) &&
        hook(GetRadiusFromCornerStyle, reinterpret_cast<void*>(&getRadiusFromStyleHook),
             reinterpret_cast<void**>(&getRadiusFromStyleOriginal)) &&
        hook(GetFloatCornerRadiusForCurrentStyle, reinterpret_cast<void*>(&getFloatRadiusHook),
             reinterpret_cast<void**>(&getFloatRadiusOriginal));
    backdrops = installed && qs::windows::dwmclip::backdrop::supported() &&
        hook(TopLevelDestructor, reinterpret_cast<void*>(&topLevelDestructorHook),
             reinterpret_cast<void**>(&topLevelDestructorOriginal)) &&
        hook(SourceConstantAlphaUpdated, reinterpret_cast<void*>(&alphaUpdatedHook),
             reinterpret_cast<void**>(&alphaUpdatedOriginal)) &&
        hook(TopLevelOffsetUpdated, reinterpret_cast<void*>(&offsetUpdatedHook),
             reinterpret_cast<void**>(&offsetUpdatedOriginal));
    if (backdrops) {
        // Windows.UI.Composition keeps the blur effect object, whose code lives here, after a
        // stop; unloading this DLL would leave DWM calling into unmapped code.
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&RiceportDwmClipStart), &self);
        auto* base = const_cast<BYTE*>(module);
        qs::windows::dwmclip::backdrop::configure({
            .module = module,
            .moduleSize = config.udwmImageSize,
            .desktopManagerSlot = base + config.symbolRvas[DesktopManagerInstance],
            .dwmLock = reinterpret_cast<CRITICAL_SECTION*>(base + config.symbolRvas[DwmInstanceLock]),
            .createFromSharedHandle = base + config.symbolRvas[CreateFromSharedHandle],
            .insertRelative = base + config.symbolRvas[InsertRelative],
            .removeFromCollection = base + config.symbolRvas[RemoveFromCollection],
            .setOpacity = base + config.symbolRvas[VisualSetOpacity],
            .updateOpacity = base + config.symbolRvas[VisualUpdateOpacity],
            .setClip = base + config.symbolRvas[VisualProxySetClip],
            .borderVftable = base + config.symbolRvas[WindowBorderVftable],
            .ownerProcess = &ownerProcess,
            .setOffset = base + config.symbolRvas[VisualSetOffset],
        });
        backdropThrottle = findBackdropThrottle(config);
        if (backdropThrottle) {
            backdropThrottleOriginal = *backdropThrottle;
            *backdropThrottle = 0;
        }
    }

    if (!installed || MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
        ReleaseSRWLockExclusive(&stateLock);
        return ERROR_GEN_FAILURE;
    }
    ownerProcess = owner.release();
    readyEvent = event.release();
    active.store(true, std::memory_order_release);
    if (!SetEvent(readyEvent)) {
        const auto code = GetLastError();
        active.store(false, std::memory_order_release);
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
        CloseHandle(ownerProcess);
        ownerProcess = nullptr;
        CloseHandle(readyEvent);
        readyEvent = nullptr;
        ReleaseSRWLockExclusive(&stateLock);
        return FAIL_READY_EVENT | (code & 0xffff);
    }
    ReleaseSRWLockExclusive(&stateLock);
    return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) DWORD WINAPI RiceportDwmClipStop(void*) {
    AcquireSRWLockExclusive(&stateLock);
    active.store(false, std::memory_order_release);
    if (readyEvent) ResetEvent(readyEvent);
    MH_DisableHook(MH_ALL_HOOKS);
    if (backdrops) qs::windows::dwmclip::backdrop::clear();
    if (backdropThrottle) *backdropThrottle = backdropThrottleOriginal;
    backdropThrottle = nullptr;
    backdrops = false;
    MH_Uninitialize();
    if (ownerProcess) { CloseHandle(ownerProcess); ownerProcess = nullptr; }
    if (readyEvent) { CloseHandle(readyEvent); readyEvent = nullptr; }
    AcquireSRWLockExclusive(&borderLock);
    borderOwners.clear();
    ReleaseSRWLockExclusive(&borderLock);
    ReleaseSRWLockExclusive(&stateLock);
    return ERROR_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE dll, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(dll);
    return TRUE;
}
