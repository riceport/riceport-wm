// Interop interfaces and DWM layouts for builds 26020+ follow DWMBlurGlass (Maplespe, ALTaleX531), LGPL-3.0-or-later.
#include "backdrop.hpp"

#include <unordered_map>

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

constexpr std::size_t TOP_LEVEL_VISUAL_SLOT = 31;
constexpr std::size_t VISUAL_COLLECTION_OFFSET = 144;
constexpr std::size_t VISUAL_PROPERTIES_OFFSET = 36;
constexpr BYTE NO_CLONE_FLAG = 8;

struct Entry {
    HWND hwnd = nullptr;
    void* parent = nullptr;
    void* udwmVisual = nullptr;
    winrt::com_ptr<InteropCompositionTarget> target;
    wuc::ContainerVisual root {nullptr};
    wuc::SpriteVisual sprite {nullptr};
    wuc::CompositionRoundedRectangleGeometry shape {nullptr};
};

Api gApi;
std::unordered_map<void*, Entry> gEntries;
wuc::CompositionEffectFactory gBlurFactory {nullptr};

void releaseVisual(void* visual) {
    if (!visual) return;
    auto* count = reinterpret_cast<volatile LONG*>(static_cast<BYTE*>(visual) + 8);
    if (InterlockedDecrement(count) == 0) {
        auto* table = *reinterpret_cast<void***>(visual);
        reinterpret_cast<DeletingDestructorFn>(table[0])(visual, 1);
    }
}

void* collectionOf(void* visual) { return static_cast<BYTE*>(visual) + VISUAL_COLLECTION_OFFSET; }

bool insideModule(const void* address) {
    const auto* byte = static_cast<const BYTE*>(address);
    return byte >= gApi.module && byte < gApi.module + gApi.moduleSize;
}

void* canvasOf(void* topLevel) {
    auto* visual = reinterpret_cast<void**>(topLevel)[TOP_LEVEL_VISUAL_SLOT];
    if (!visual) return nullptr;
    MEMORY_BASIC_INFORMATION memory {};
    if (!VirtualQuery(visual, &memory, sizeof(memory)) || memory.State != MEM_COMMIT) return nullptr;
    const auto refs = *reinterpret_cast<const LONG*>(static_cast<const BYTE*>(visual) + 8);
    if (refs <= 0 || refs > 0x10000) return nullptr;
    return insideModule(*reinterpret_cast<void* const*>(visual)) ? visual : nullptr;
}

IDCompositionDesktopDevice* interopDevice() {
    auto* manager = *static_cast<void**>(gApi.desktopManagerSlot);
    if (!manager) return nullptr;
    auto* holder = reinterpret_cast<void**>(manager)[6];
    if (!holder) return nullptr;
    return static_cast<IDCompositionDesktopDevice**>(holder)[4];
}

void detach(Entry& entry) {
    if (entry.parent && entry.udwmVisual)
        reinterpret_cast<RemoveFn>(gApi.removeFromCollection)(collectionOf(entry.parent), entry.udwmVisual);
    releaseVisual(entry.udwmVisual);
    entry.udwmVisual = nullptr;
    entry.parent = nullptr;
    if (entry.root) entry.root.Children().RemoveAll();
    entry.sprite = nullptr;
    entry.shape = nullptr;
    entry.root = nullptr;
    entry.target = nullptr;
}

bool attach(Entry& entry, void* parent) {
    auto* device = interopDevice();
    if (!device) return false;
    auto* table = *reinterpret_cast<void***>(device);

    wuc::Compositor compositor {nullptr};
    if (FAILED(device->QueryInterface(winrt::guid_of<wuc::Compositor>(), winrt::put_abi(compositor)))) return false;

    entry.root = compositor.CreateContainerVisual();
    entry.sprite = compositor.CreateSpriteVisual();
    entry.sprite.RelativeSizeAdjustment({1.0f, 1.0f});
    if (!gBlurFactory) gBlurFactory = compositor.CreateEffectFactory(winrt::make<BlurEffect>());
    auto brush = gBlurFactory.CreateBrush();
    brush.SetSourceParameter(L"Backdrop", compositor.CreateBackdropBrush());
    entry.sprite.Brush(brush);
    entry.root.Children().InsertAtBottom(entry.sprite);
    entry.shape = compositor.CreateRoundedRectangleGeometry();
    entry.root.Clip(compositor.CreateGeometricClip(entry.shape));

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
    static_cast<BYTE*>(visual)[VISUAL_PROPERTIES_OFFSET] |= NO_CLONE_FLAG;

    if (FAILED(reinterpret_cast<InsertRelativeFn>(gApi.insertRelative)(collectionOf(parent), visual, nullptr, true, true))) {
        releaseVisual(visual);
        return false;
    }
    entry.udwmVisual = visual;
    entry.parent = parent;
    return true;
}

void place(Entry& entry, HWND hwnd, float radius) {
    RECT window {};
    RECT frame {};
    if (!GetWindowRect(hwnd, &window)) return;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) frame = window;
    const float width = static_cast<float>(frame.right - frame.left);
    const float height = static_cast<float>(frame.bottom - frame.top);
    entry.root.Offset({static_cast<float>(frame.left - window.left), static_cast<float>(frame.top - window.top), 0.0f});
    entry.root.Size({width, height});
    entry.shape.Size({width, height});
    entry.shape.CornerRadius({radius, radius});
    if (auto* device = interopDevice()) device->Commit();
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

void configure(const Api& api) { gApi = api; }

void update(void* topLevel, HWND hwnd, float radius) {
    if (!topLevel || !gApi.desktopManagerSlot) return;
    const bool wanted = hwnd && GetPropW(hwnd, L"qs.blur") != nullptr;
    auto found = gEntries.find(topLevel);
    if (!wanted) {
        if (found != gEntries.end()) {
            detach(found->second);
            gEntries.erase(found);
        }
        return;
    }
    try {
        auto* parent = canvasOf(topLevel);
        if (!parent) return;
        auto& entry = gEntries[topLevel];
        if (entry.parent != parent) {
            detach(entry);
            if (!attach(entry, parent)) {
                detach(entry);
                gEntries.erase(topLevel);
                return;
            }
        }
        entry.hwnd = hwnd;
        place(entry, hwnd, radius);
    } catch (...) {
        auto failed = gEntries.find(topLevel);
        if (failed != gEntries.end()) {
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
