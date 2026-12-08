// Interop interfaces and DWM layouts for builds 26020+ follow DWMBlurGlass (Maplespe, ALTaleX531), LGPL-3.0-or-later.
#include "backdrop.hpp"

#include <cmath>
#include <iterator>

#include <algorithm>
#include <unordered_map>
#include <vector>

#include <d2d1effects.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <windows.graphics.effects.interop.h>
#include <windows.ui.composition.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <winrt/Windows.UI.Composition.h>

namespace qs::windows::dwmclip::backdrop {

namespace {

namespace wuc = winrt::Windows::UI::Composition;
namespace wge = winrt::Windows::Graphics::Effects;
namespace abi = ABI::Windows::Graphics::Effects;

constexpr float BLUR_DEVIATION = 12.0f;

struct BlurEffect: winrt::implements<BlurEffect, wge::IGraphicsEffect, wge::IGraphicsEffectSource, abi::IGraphicsEffectD2D1Interop> {
    winrt::hstring mName {L"Blur"};
    wge::IGraphicsEffectSource mSource {wuc::CompositionEffectSourceParameter {L"Backdrop"}};

    winrt::hstring Name() { return this->mName; }
    void Name(const winrt::hstring& name) { this->mName = name; }

    HRESULT STDMETHODCALLTYPE GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        *id = CLSID_D2D1GaussianBlur;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNamedPropertyMapping(LPCWSTR, UINT*, abi::GRAPHICS_EFFECT_PROPERTY_MAPPING*) noexcept override {
        return E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 3;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(UINT index, ABI::Windows::Foundation::IPropertyValue** value) noexcept override {
        if (!value) return E_POINTER;
        try {
            winrt::Windows::Foundation::IInspectable boxed {nullptr};
            switch (index) {
            case D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION: boxed = winrt::Windows::Foundation::PropertyValue::CreateSingle(BLUR_DEVIATION); break;
            case D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION: boxed = winrt::Windows::Foundation::PropertyValue::CreateUInt32(D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED); break;
            case D2D1_GAUSSIANBLUR_PROP_BORDER_MODE: boxed = winrt::Windows::Foundation::PropertyValue::CreateUInt32(D2D1_BORDER_MODE_HARD); break;
            default: return E_INVALIDARG;
            }
            *value = boxed.as<ABI::Windows::Foundation::IPropertyValue>().detach();
            return S_OK;
        } catch (...) {
            return winrt::to_hresult();
        }
    }
    HRESULT STDMETHODCALLTYPE GetSourceCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSource(UINT index, abi::IGraphicsEffectSource** source) noexcept override {
        if (!source) return E_POINTER;
        if (index != 0) return E_INVALIDARG;
        this->mSource.as<abi::IGraphicsEffectSource>().copy_to(source);
        return S_OK;
    }
};

MIDL_INTERFACE("EACDD04C-117E-4E17-88F4-D1B12B0E3D89")
InteropCompositionTarget: IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetRoot(IDCompositionVisual* visual) = 0;
};

MIDL_INTERFACE("DBA1813C-60C5-4A42-A4D2-3380CDDCE8A1")
IVisualTargetPartner: IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetRoot(ABI::Windows::UI::Composition::IVisual** root) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetRoot(ABI::Windows::UI::Composition::IVisual* root) = 0;
};

using CreateSharedResourceFn = HRESULT(STDMETHODCALLTYPE*)(void*, REFIID, void**);
using OpenSharedResourceHandleFn = HRESULT(STDMETHODCALLTYPE*)(void*, InteropCompositionTarget*, HANDLE*);
using CreateFromSharedHandleFn = HRESULT (*)(HANDLE, void**);
using InsertRelativeFn = HRESULT (*)(void*, void*, void*, bool, bool);
using RemoveFn = HRESULT (*)(void*, void*);
using DeletingDestructorFn = void* (*)(void*, unsigned int);

// CTopLevelWindow::ShowWindow(false) hides a window by disconnecting this visual, the window's
// CWindowBorder, from its parent.
constexpr std::size_t TOP_LEVEL_BORDER_SLOT = 0xe0 / sizeof(void*);
// CWindowBorder::SetContent: the window's content visual, and the rounded rectangle geometry the
// border clips it with (kept current by CWindowBorder::SetClipRectangle).
constexpr std::size_t BORDER_CONTENT_OFFSET = 0xd0;
constexpr std::size_t BORDER_CLIP_OFFSET = 0xd8;
constexpr std::size_t VISUAL_PROXY_OFFSET = 0x10;
constexpr std::size_t VISUAL_COLLECTION_OFFSET = 144;
constexpr std::size_t VISUAL_PROPERTIES_OFFSET = 36;
constexpr BYTE NO_CLONE_FLAG = 8;
constexpr std::size_t COLLECTION_ITEMS_OFFSET = 8;
constexpr std::size_t COLLECTION_COUNT_OFFSET = 0x20;
constexpr std::size_t SET_OPACITY_SLOT = 11;
constexpr std::size_t UPDATE_OPACITY_SLOT = 18;

using SetClipFn = HRESULT (*)(void*, void*);
using SetOffsetFn = void (*)(void*, const POINT*);
constexpr std::size_t VISUAL_OFFSET_OFFSET = 0x40;
using SetOpacityFn = void (*)(void*, double);
using UpdateOpacityFn = long (*)(void*);

// One backdrop per window: a live blur the size of the whole screen, the bottom child of the
// window's CWindowBorder, clipped with the very geometry the border clips the window's content
// with. DWM moves, resizes, hides and orders it together with the window.
struct Entry {
    HWND hwnd = nullptr;
    void* border = nullptr;
    void* udwmVisual = nullptr;
    winrt::com_ptr<InteropCompositionTarget> target;
    wuc::ContainerVisual root {nullptr};
    wuc::SpriteVisual sprite {nullptr};
    HANDLE sharedSource = nullptr;
    void* sharedVisual = nullptr;
    // A layered window's alpha is a group opacity on the whole CTopLevelWindow, which would leave
    // the backdrop brush nothing to sample. It is moved onto the border's other children (content
    // and border line) instead; these keep their own opacity in `original`.
    double alpha = -1.0;
    std::unordered_map<void*, double> original;
};

Api gApi;
std::unordered_map<void*, Entry> gEntries;
wuc::CompositionEffectFactory gBlurFactory {nullptr};
std::ptrdiff_t gOpacityOffset = -1;

bool insideModule(const void* address) {
    const auto* byte = static_cast<const BYTE*>(address);
    return byte >= gApi.module && byte < gApi.module + gApi.moduleSize;
}

bool readable(const void* address) {
    MEMORY_BASIC_INFORMATION memory {};
    return address && VirtualQuery(address, &memory, sizeof(memory)) && memory.State == MEM_COMMIT &&
           (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
}

// Children may be visuals from other modules (Windows.UI.Composition interop, Mica); only uDWM's
// own CVisual layout is known, so anything else is left alone.
bool udwmVisual(const void* visual) {
    return visual && insideModule(*reinterpret_cast<const void* const*>(visual));
}

void releaseVisual(void* visual) {
    if (!visual) return;
    auto* count = reinterpret_cast<volatile LONG*>(static_cast<BYTE*>(visual) + 8);
    if (InterlockedDecrement(count) == 0) {
        auto* table = *reinterpret_cast<void***>(visual);
        reinterpret_cast<DeletingDestructorFn>(table[0])(visual, 1);
    }
}

void* collectionOf(void* visual) { return static_cast<BYTE*>(visual) + VISUAL_COLLECTION_OFFSET; }

struct Children {
    void* const* items = nullptr;
    UINT count = 0;
};

Children childrenOf(void* visual) {
    if (!udwmVisual(visual)) return {};
    auto* collection = static_cast<BYTE*>(collectionOf(visual));
    Children children {*reinterpret_cast<void* const* const*>(collection + COLLECTION_ITEMS_OFFSET),
                       *reinterpret_cast<const UINT*>(collection + COLLECTION_COUNT_OFFSET)};
    if (!children.items || children.count > 256) return {};
    return children;
}

bool contains(void* parent, const void* visual) {
    const auto children = childrenOf(parent);
    for (UINT i = 0; i < children.count; ++i)
        if (children.items[i] == visual) return true;
    return false;
}

void* fieldOf(void* object, std::size_t offset) {
    return *reinterpret_cast<void* const*>(static_cast<const BYTE*>(object) + offset);
}

// The window's CWindowBorder, checked by its vtable so a different layout is never touched.
void* borderOf(void* topLevel) {
    auto* border = reinterpret_cast<void**>(topLevel)[TOP_LEVEL_BORDER_SLOT];
    if (!readable(border) || !gApi.borderVftable) return nullptr;
    if (*reinterpret_cast<void* const*>(border) != gApi.borderVftable) return nullptr;
    auto* content = fieldOf(border, BORDER_CONTENT_OFFSET);
    auto* clip = fieldOf(border, BORDER_CLIP_OFFSET);
    if (!readable(content) || !readable(clip) || !contains(border, content)) return nullptr;
    return border;
}

// CVisual::SetOpacity stores the value with `movsd [rcx+disp8], xmm1`; read the field from there
// instead of trusting a fixed layout.
void findOpacityField() {
    gOpacityOffset = -1;
    if (!gApi.setOpacity || !gApi.updateOpacity) return;
    const auto* code = static_cast<const BYTE*>(gApi.setOpacity);
    for (int i = 0; i + 5 <= 0x40; ++i) {
        if (code[i] == 0xF2 && code[i + 1] == 0x0F && code[i + 2] == 0x11 && code[i + 3] == 0x49) {
            gOpacityOffset = code[i + 4];
            return;
        }
        if (code[i] == 0xC3) return;
    }
}

bool opacityReady(void* topLevel) {
    if (gOpacityOffset < 0) return false;
    auto* const* table = *reinterpret_cast<void* const* const*>(topLevel);
    return table[SET_OPACITY_SLOT] == gApi.setOpacity && table[UPDATE_OPACITY_SLOT] == gApi.updateOpacity;
}

double opacityOf(void* visual) {
    return *reinterpret_cast<const double*>(static_cast<const BYTE*>(visual) + gOpacityOffset);
}

void setOpacity(void* visual, double value) {
    if (!udwmVisual(visual)) return;
    auto* const* table = *reinterpret_cast<void* const* const*>(visual);
    if (!insideModule(table[SET_OPACITY_SLOT]) || !insideModule(table[UPDATE_OPACITY_SLOT])) return;
    if (std::fabs(opacityOf(visual) - value) < 0.0001) return;
    reinterpret_cast<SetOpacityFn>(table[SET_OPACITY_SLOT])(visual, value);
    reinterpret_cast<UpdateOpacityFn>(table[UPDATE_OPACITY_SLOT])(visual);
}

// The border's children other than the backdrop: the window's content and its border line.
std::vector<void*> fadeTargets(const Entry& entry) {
    std::vector<void*> targets;
    const auto children = childrenOf(entry.border);
    for (UINT i = 0; i < children.count; ++i)
        if (children.items[i] && children.items[i] != entry.udwmVisual && udwmVisual(children.items[i]))
            targets.push_back(children.items[i]);
    return targets;
}

void distribute(Entry& entry, void* topLevel) {
    if (!entry.border || !entry.udwmVisual || !opacityReady(topLevel)) return;
    if (entry.alpha < 0.0) entry.alpha = opacityOf(topLevel);
    if (entry.alpha >= 0.9999 && entry.original.empty()) return;
    const auto targets = fadeTargets(entry);
    for (auto it = entry.original.begin(); it != entry.original.end();)
        it = std::find(targets.begin(), targets.end(), it->first) != targets.end() ? std::next(it) : entry.original.erase(it);
    for (auto* visual: targets) {
        auto found = entry.original.find(visual);
        if (found == entry.original.end()) found = entry.original.emplace(visual, opacityOf(visual)).first;
        setOpacity(visual, found->second * entry.alpha);
    }
    setOpacity(topLevel, 1.0);
}

void restore(Entry& entry, void* topLevel) {
    if (entry.alpha < 0.0 || entry.original.empty() || !opacityReady(topLevel)) return;
    for (auto* visual: fadeTargets(entry)) {
        const auto found = entry.original.find(visual);
        if (found != entry.original.end()) setOpacity(visual, found->second);
    }
    setOpacity(topLevel, entry.alpha);
    entry.original.clear();
}

IDCompositionDesktopDevice* interopDevice() {
    auto* manager = *static_cast<void**>(gApi.desktopManagerSlot);
    if (!manager) return nullptr;
    auto* holder = reinterpret_cast<void**>(manager)[6];
    if (!holder) return nullptr;
    return static_cast<IDCompositionDesktopDevice**>(holder)[4];
}

void detach(Entry& entry) {
    if (entry.sharedVisual && entry.udwmVisual)
        reinterpret_cast<RemoveFn>(gApi.removeFromCollection)(collectionOf(entry.udwmVisual), entry.sharedVisual);
    releaseVisual(entry.sharedVisual);
    entry.sharedVisual = nullptr;
    if (entry.border && entry.udwmVisual)
        reinterpret_cast<RemoveFn>(gApi.removeFromCollection)(collectionOf(entry.border), entry.udwmVisual);
    releaseVisual(entry.udwmVisual);
    entry.udwmVisual = nullptr;
    entry.border = nullptr;
    if (entry.root) entry.root.Children().RemoveAll();
    entry.sprite = nullptr;
    entry.root = nullptr;
    entry.target = nullptr;
    entry.sharedSource = nullptr;
}

bool insert(Entry& entry, void* border, void* visual) {
    // Lower in a VisualCollection draws first: the backdrop goes before the border's first child.
    const auto children = childrenOf(border);
    if (!children.count || !children.items[0]) {
        releaseVisual(visual);
        return false;
    }
    static_cast<BYTE*>(visual)[VISUAL_PROPERTIES_OFFSET] |= NO_CLONE_FLAG;

    auto* proxy = fieldOf(visual, VISUAL_PROXY_OFFSET);
    if (!readable(proxy) ||
        FAILED(reinterpret_cast<SetClipFn>(gApi.setClip)(proxy, fieldOf(border, BORDER_CLIP_OFFSET)))) {
        releaseVisual(visual);
        return false;
    }
    if (FAILED(reinterpret_cast<InsertRelativeFn>(gApi.insertRelative)(collectionOf(border), visual, children.items[0], false, true))) {
        releaseVisual(visual);
        return false;
    }
    entry.udwmVisual = visual;
    entry.border = border;
    return true;
}

bool attach(Entry& entry, void* border, bool brush = true);

POINT offsetOf(const void* visual) {
    return *reinterpret_cast<const POINT*>(static_cast<const BYTE*>(visual) + VISUAL_OFFSET_OFFSET);
}

bool borderOrigin(void* topLevel, void* border, POINT& origin) {
    if (!udwmVisual(topLevel) || !udwmVisual(border)) return false;
    origin = offsetOf(topLevel);
    const auto children = childrenOf(topLevel);
    for (UINT i = 0; i < children.count; ++i) {
        auto* child = children.items[i];
        if (child == border) break;
        if (child && udwmVisual(child) && contains(child, border)) {
            const auto between = offsetOf(child);
            origin.x += between.x;
            origin.y += between.y;
            break;
        }
    }
    const auto own = offsetOf(border);
    origin.x += own.x;
    origin.y += own.y;
    return true;
}

void placeShared(Entry& entry, void* topLevel) {
    if (!entry.sharedVisual || !entry.border || !gApi.setOffset) return;
    POINT origin {};
    if (!borderOrigin(topLevel, entry.border, origin)) return;
    const POINT shift {GetSystemMetrics(SM_XVIRTUALSCREEN) - origin.x, GetSystemMetrics(SM_YVIRTUALSCREEN) - origin.y};
    reinterpret_cast<SetOffsetFn>(gApi.setOffset)(entry.sharedVisual, &shift);
}

bool attachShared(Entry& entry, void* border, HANDLE remote) {
    if (!gApi.ownerProcess || !*gApi.ownerProcess || !gApi.setOffset) return false;
    if (!attach(entry, border, false)) return false;
    HANDLE shared = nullptr;
    if (!DuplicateHandle(*gApi.ownerProcess, remote, GetCurrentProcess(), &shared, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return false;
    void* visual = nullptr;
    const auto created = reinterpret_cast<CreateFromSharedHandleFn>(gApi.createFromSharedHandle)(shared, &visual);
    CloseHandle(shared);
    if (FAILED(created) || !visual) return false;
    static_cast<BYTE*>(visual)[VISUAL_PROPERTIES_OFFSET] |= NO_CLONE_FLAG;
    if (FAILED(reinterpret_cast<InsertRelativeFn>(gApi.insertRelative)(collectionOf(entry.udwmVisual), visual, nullptr, false, true))) {
        releaseVisual(visual);
        return false;
    }
    entry.sharedVisual = visual;
    entry.sharedSource = remote;
    return true;
}

bool attach(Entry& entry, void* border, bool brush) {
    const auto children = childrenOf(border);
    if (!children.count || !children.items[0]) return false;
    auto* device = interopDevice();
    if (!device) return false;
    auto* table = *reinterpret_cast<void***>(device);

    wuc::Compositor compositor {nullptr};
    if (FAILED(device->QueryInterface(winrt::guid_of<wuc::Compositor>(), winrt::put_abi(compositor)))) return false;

    entry.root = compositor.CreateContainerVisual();
    entry.root.Size({static_cast<float>(GetSystemMetrics(SM_CXVIRTUALSCREEN)),
                     static_cast<float>(GetSystemMetrics(SM_CYVIRTUALSCREEN))});
    if (brush) {
        entry.sprite = compositor.CreateSpriteVisual();
        entry.sprite.RelativeSizeAdjustment({1.0f, 1.0f});
        if (!gBlurFactory) gBlurFactory = compositor.CreateEffectFactory(winrt::make<BlurEffect>());
        auto blur = gBlurFactory.CreateBrush();
        blur.SetSourceParameter(L"Backdrop", compositor.CreateBackdropBrush());
        entry.sprite.Brush(blur);
        entry.root.Children().InsertAtBottom(entry.sprite);
    }

    if (FAILED(reinterpret_cast<CreateSharedResourceFn>(table[27])(
            device, __uuidof(InteropCompositionTarget), entry.target.put_void())))
        return false;
    if (FAILED(entry.target.as<IVisualTargetPartner>()->SetRoot(
            entry.root.as<ABI::Windows::UI::Composition::IVisual>().get())))
        return false;
    if (FAILED(device->Commit())) return false;

    HANDLE shared = nullptr;
    if (FAILED(reinterpret_cast<OpenSharedResourceHandleFn>(table[28])(device, entry.target.get(), &shared)))
        return false;
    void* visual = nullptr;
    const auto created = reinterpret_cast<CreateFromSharedHandleFn>(gApi.createFromSharedHandle)(shared, &visual);
    CloseHandle(shared);
    if (FAILED(created) || !visual) return false;
    return insert(entry, border, visual);
}

} // namespace

bool supported() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    auto* ntdll = GetModuleHandleW(L"ntdll.dll");
    auto* getVersion = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW version {sizeof(version)};
    if (!getVersion || getVersion(&version) != 0) return false;
    return version.dwBuildNumber >= 26020 && version.dwBuildNumber < 28000;
}

void configure(const Api& api) {
    gApi = api;
    findOpacityField();
}

void alphaUpdated(void* topLevel) {
    auto found = gEntries.find(topLevel);
    if (found == gEntries.end() || !opacityReady(topLevel)) return;
    auto& entry = found->second;
    entry.alpha = opacityOf(topLevel);
    distribute(entry, topLevel);
    if (auto* device = interopDevice()) device->Commit();
}

void offsetUpdated(void* topLevel) {
    auto found = gEntries.find(topLevel);
    if (found == gEntries.end() || !found->second.sharedVisual) return;
    placeShared(found->second, topLevel);
}

void update(void* topLevel, HWND hwnd, float) {
    if (!topLevel || !gApi.desktopManagerSlot) return;
    const bool wanted = hwnd && GetPropW(hwnd, L"qs.blur") != nullptr;
    auto found = gEntries.find(topLevel);
    if (!wanted) {
        if (found != gEntries.end()) {
            restore(found->second, topLevel);
            detach(found->second);
            gEntries.erase(found);
            if (auto* device = interopDevice()) device->Commit();
        }
        return;
    }
    try {
        auto* border = borderOf(topLevel);
        if (!border) return;
        auto& entry = gEntries[topLevel];
        if (entry.border == border && !contains(border, entry.udwmVisual)) {
            // DWM rebuilt the border's children and dropped the backdrop; ours is still referenced.
            releaseVisual(entry.udwmVisual);
            entry.udwmVisual = nullptr;
            entry.border = nullptr;
            entry.original.clear();
        }
        auto* source = static_cast<HANDLE>(GetPropW(hwnd, L"qs.xraysrc"));
        if (entry.border != border || entry.sharedSource != source) {
            restore(entry, topLevel);
            detach(entry);
            if (!(source ? attachShared(entry, border, source) : attach(entry, border))) {
                detach(entry);
                gEntries.erase(topLevel);
                return;
            }
        }
        entry.hwnd = hwnd;
        placeShared(entry, topLevel);
        distribute(entry, topLevel);
        if (auto* device = interopDevice()) device->Commit();
    } catch (...) {
        auto failed = gEntries.find(topLevel);
        if (failed != gEntries.end()) {
            restore(failed->second, topLevel);
            detach(failed->second);
            gEntries.erase(failed);
        }
    }
}

void forget(void* topLevel) {
    auto found = gEntries.find(topLevel);
    if (found == gEntries.end()) return;
    try {
        detach(found->second);
    } catch (...) {
    }
    gEntries.erase(found);
}

void clear() {
    if (gApi.dwmLock) EnterCriticalSection(gApi.dwmLock);
    for (auto& [topLevel, entry]: gEntries) {
        try {
            restore(entry, topLevel);
            detach(entry);
        } catch (...) {
        }
    }
    gEntries.clear();
    gBlurFactory = nullptr;
    if (auto* device = gApi.desktopManagerSlot ? interopDevice() : nullptr) device->Commit();
    if (gApi.dwmLock) LeaveCriticalSection(gApi.dwmLock);
    DwmFlush();
    DwmFlush();
}

} // namespace qs::windows::dwmclip::backdrop
