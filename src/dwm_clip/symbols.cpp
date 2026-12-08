#include "symbols.hpp"
#include "hwnd_offset.hpp"

#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <string_view>
#include <string>
#include <vector>

#include <dbghelp.h>
#include <winhttp.h>
#include <shlobj.h>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winhttp.lib")

namespace qs::windows::dwmclip {
namespace {

struct ScopedHandle {
    HANDLE value = nullptr;
    explicit ScopedHandle(HANDLE h = nullptr): value(h) {}
    ~ScopedHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
};

struct HttpHandle {
    HINTERNET value = nullptr;
    explicit HttpHandle(HINTERNET h = nullptr): value(h) {}
    ~HttpHandle() { if (value) WinHttpCloseHandle(value); }
    HttpHandle(const HttpHandle&) = delete;
    HttpHandle& operator=(const HttpHandle&) = delete;
};

struct PdbInfo {
    std::wstring name;
    std::wstring key;
    DWORD timestamp = 0;
    DWORD imageSize = 0;
};

std::wstring systemModule(const wchar_t* name) {
    wchar_t directory[MAX_PATH] {};
    if (!GetSystemDirectoryW(directory, MAX_PATH)) return {};
    return std::wstring(directory) + L"\\" + name;
}

std::wstring systemUdwm() { return systemModule(L"uDWM.dll"); }

bool readPdbInfo(const std::wstring& file, PdbInfo& info, const char* expected = "udwm.pdb") {
    ScopedHandle handle(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (handle.value == INVALID_HANDLE_VALUE) return false;
    ScopedHandle mapping(CreateFileMappingW(handle.value, nullptr, PAGE_READONLY | SEC_IMAGE,
                                            0, 0, nullptr));
    if (!mapping.value) return false;
    const auto* base = static_cast<const BYTE*>(MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, 0));
    if (!base) return false;
    auto done = [&]() { UnmapViewOfFile(base); };
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x100000) {
        done();
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        done();
        return false;
    }
    info.timestamp = nt->FileHeader.TimeDateStamp;
    info.imageSize = nt->OptionalHeader.SizeOfImage;
    const auto& entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (!entry.VirtualAddress || entry.Size < sizeof(IMAGE_DEBUG_DIRECTORY) ||
        entry.VirtualAddress > info.imageSize - entry.Size) {
        done();
        return false;
    }
    auto* debug = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + entry.VirtualAddress);
    bool found = false;
    for (DWORD i = 0; i < entry.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i) {
        if (debug[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || debug[i].SizeOfData < 25 ||
            debug[i].AddressOfRawData > info.imageSize - debug[i].SizeOfData) continue;
        const auto* p = base + debug[i].AddressOfRawData;
        if (memcmp(p, "RSDS", 4) != 0) continue;
        const auto* guid = reinterpret_cast<const GUID*>(p + 4);
        const auto age = *reinterpret_cast<const DWORD*>(p + 20);
        const auto* filename = reinterpret_cast<const char*>(p + 24);
        const auto maxLength = debug[i].SizeOfData - 24;
        const auto* end = static_cast<const char*>(memchr(filename, 0, maxLength));
        if (!end || end == filename) continue;
        std::string pdbName(filename, end);
        const auto slash = pdbName.find_last_of("\\/");
        if (slash != std::string::npos) pdbName.erase(0, slash + 1);
        if (_stricmp(pdbName.c_str(), expected) != 0) continue;
        info.name = std::wstring(expected, expected + strlen(expected));
        wchar_t key[128] {};
        swprintf_s(key, L"%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%X",
                   guid->Data1, guid->Data2, guid->Data3,
                   guid->Data4[0], guid->Data4[1], guid->Data4[2], guid->Data4[3],
                   guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7], age);
        info.key = key;
        found = true;
        break;
    }
    done();
    return found;
}

std::size_t readHwndOffset(const std::wstring& file, std::uint32_t rva, std::uint32_t imageSize) {
    if (rva < 0x1000 || rva > imageSize - 128) return SIZE_MAX;
    ScopedHandle handle(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (handle.value == INVALID_HANDLE_VALUE) return SIZE_MAX;
    ScopedHandle mapping(CreateFileMappingW(handle.value, nullptr, PAGE_READONLY | SEC_IMAGE,
                                            0, 0, nullptr));
    if (!mapping.value) return SIZE_MAX;
    const auto* base = static_cast<const BYTE*>(MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, 0));
    if (!base) return SIZE_MAX;
    const auto offset = detectHwndOffset(base + rva);
    UnmapViewOfFile(base);
    return offset;
}

bool downloadPdb(const std::filesystem::path& destination, const PdbInfo& info) {
    std::error_code ec;
    std::filesystem::create_directories(destination.parent_path(), ec);
    if (ec) return false;
    HttpHandle session(WinHttpOpen(L"Riceport DWM clip symbol resolver/1.0",
                                  WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.value) return false;
    WinHttpSetTimeouts(session.value, 15000, 15000, 30000, 30000);
    HttpHandle connection(WinHttpConnect(session.value, L"msdl.microsoft.com",
                                         INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection.value) return false;
    const auto resource = L"/download/symbols/" + info.name + L"/" + info.key + L"/" + info.name;
    HttpHandle request(WinHttpOpenRequest(connection.value, L"GET", resource.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         WINHTTP_FLAG_SECURE));
    if (!request.value || !WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS,
                                              0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.value, nullptr)) return false;
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &status, &statusSize, WINHTTP_NO_HEADER_INDEX) || status != 200)
        return false;
    const auto partial = destination.wstring() + L".part";
    ScopedHandle output(CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr));
    if (output.value == INVALID_HANDLE_VALUE) return false;
    std::array<BYTE, 65536> buffer {};
    std::uint64_t total = 0;
    bool success = true;
    for (;;) {
        DWORD received = 0;
        if (!WinHttpReadData(request.value, buffer.data(), static_cast<DWORD>(buffer.size()), &received)) {
            success = false;
            break;
        }
        if (!received) break;
        total += received;
        if (total > 200ull * 1024 * 1024) { success = false; break; }
        DWORD written = 0;
        if (!WriteFile(output.value, buffer.data(), received, &written, nullptr) || written != received) {
            success = false;
            break;
        }
    }
    CloseHandle(output.value);
    output.value = nullptr;
    if (!success || total < 1024) {
        DeleteFileW(partial.c_str());
        return false;
    }
    if (!MoveFileExW(partial.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(partial.c_str());
        return false;
    }
    return true;
}

struct Scan {
    Configuration* config;
    std::array<bool, SymbolCount> found {};
    bool ambiguous = false;
    std::size_t visited = 0;
    std::vector<std::wstring> samples;
};

std::wstring normalizedSymbol(std::wstring name) {
    constexpr wchar_t token[] = L" __ptr64";
    for (auto found = name.find(token); found != std::wstring::npos; found = name.find(token))
        name.erase(found, std::size(token) - 1);
    while (!name.empty() && iswspace(name.back())) name.pop_back();
    return name;
}

BOOL CALLBACK symbolCallback(PSYMBOL_INFOW symbol, ULONG, void* context) {
    auto& scan = *static_cast<Scan*>(context);
    ++scan.visited;
    wchar_t expanded[2048] {};
    if (!UnDecorateSymbolNameW(symbol->Name, expanded, 2048, UNDNAME_COMPLETE))
        wcsncpy_s(expanded, symbol->Name, _TRUNCATE);
    const std::wstring name = normalizedSymbol(expanded);
    if (scan.samples.size() < 30 &&
        (name.find(L"GetWindowData") != std::wstring::npos ||
         name.find(L"IsGhostWindow") != std::wstring::npos ||
         name.find(L"UpdateWindowVisuals") != std::wstring::npos ||
         name.find(L"SetClipRectangle") != std::wstring::npos ||
         name.find(L"SetBorderParameters") != std::wstring::npos ||
         name.find(L"CornerRadius") != std::wstring::npos ||
         name.find(L"CornerStyle") != std::wstring::npos))
        scan.samples.push_back(name);
    constexpr std::array<const wchar_t*, SymbolCount> patterns = {
        L"public: class CWindowData * __cdecl CTopLevelWindow::GetWindowData(void)const",
        L"public: bool __cdecl CWindowData::IsGhostWindow(struct HWND__ * *)const",
        L"private: long __cdecl CTopLevelWindow::UpdateWindowVisuals(void)",
        L"private: void __cdecl CWindowBorder::SetClipRectangle(class CRectangleGeometryProxy *,struct tagRECT const &)",
        L"public: long __cdecl CWindowBorder::SetBorderParameters(struct tagRECT const &,float,int,struct _D3DCOLORVALUE const &,enum CWindowBorder::BorderStyle,enum CWindowBorder::ShadowStyle)",
        L"private: float __cdecl CTopLevelWindow::GetRadiusFromCornerStyle(void)",
        L"public: float __cdecl CTopLevelWindow::GetFloatCornerRadiusForCurrentStyle(void)",
        L"public: static long __cdecl CVisual::CreateFromSharedHandle(void *,class CVisual * *)",
        L"public: long __cdecl VisualCollection::InsertRelative(class CVisual *,class CVisual *,bool,bool)",
        L"public: long __cdecl VisualCollection::Remove(class CVisual *)",
        L"private: virtual __cdecl CTopLevelWindow::~CTopLevelWindow(void)",
        L"public: void __cdecl CTopLevelWindow::OnSourceConstantAlphaUpdated(void)",
        L"public: virtual void __cdecl CVisual::SetOpacity(double)",
        L"public: virtual long __cdecl CVisual::UpdateOpacity(void)",
        L"public: long __cdecl CVisualProxy::SetClip(class CBaseGeometryProxy *)",
        L"public: void __cdecl CTopLevelWindow::OnOffsetUpdated(void)",
        L"public: void __cdecl CVisual::SetOffset(struct tagPOINT const *)",
        L"private: static class CDesktopManager * CDesktopManager::s_pDesktopManagerInstance",
        L"public: static class CDwmCS CDesktopManager::s_csDwmInstance",
        L"const CWindowBorder::`vftable'"
    };
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (name != patterns[i]) {
            if (i == SetClipRectangle &&
                name == L"public: void __cdecl CWindowBorder::SetClipRectangle(class CRectangleGeometryProxy *,struct tagRECT const &)") {
            } else if (i == GetFloatCornerRadiusForCurrentStyle &&
                name == L"private: float __cdecl CTopLevelWindow::GetFloatCornerRadiusForCurrentStyle(void)") {
            } else {
                continue;
            }
        }
        if (symbol->Address < 0x180000000ull || symbol->Address >= 0x180000000ull + scan.config->udwmImageSize)
            continue;
        const auto rva = static_cast<std::uint32_t>(symbol->Address - 0x180000000ull);
        if (scan.found[i] && scan.config->symbolRvas[i] != rva) scan.ambiguous = true;
        scan.config->symbolRvas[i] = rva;
        scan.found[i] = true;
    }
    return TRUE;
}

} // namespace

struct CoreScan {
    std::uint32_t rva = 0;
    bool ambiguous = false;
};

BOOL CALLBACK coreCallback(PSYMBOL_INFOW symbol, ULONG, void* context) {
    auto& scan = *static_cast<CoreScan*>(context);
    wchar_t expanded[2048] {};
    if (!UnDecorateSymbolNameW(symbol->Name, expanded, 2048, UNDNAME_COMPLETE))
        wcsncpy_s(expanded, symbol->Name, _TRUNCATE);
    const std::wstring name = normalizedSymbol(expanded);
    constexpr std::wstring_view wanted = L"CCommonRegistryData::m_backdropBlurCachingThrottleQPCTimeDelta";
    if (name.size() < wanted.size() || name.compare(name.size() - wanted.size(), wanted.size(), wanted) != 0)
        return TRUE;
    if (symbol->Address < 0x180000000ull) return TRUE;
    const auto rva = static_cast<std::uint32_t>(symbol->Address - 0x180000000ull);
    if (scan.rva && scan.rva != rva) scan.ambiguous = true;
    scan.rva = rva;
    return TRUE;
}

bool resolveCore(Configuration& config, const std::filesystem::path& cache, std::wstring& error) {
    const auto path = systemModule(L"dwmcore.dll");
    PdbInfo info;
    if (path.empty() || !readPdbInfo(path, info, "dwmcore.pdb")) {
        error = L"dwmcore.dll does not contain a valid RSDS PDB reference";
        return false;
    }
    config.coreTimestamp = info.timestamp;
    config.coreImageSize = info.imageSize;
    const auto pdb = cache / info.name / info.key / info.name;
    if (!std::filesystem::exists(pdb) && !downloadPdb(pdb, info)) {
        error = L"Cannot obtain the exact Microsoft PDB for the installed dwmcore.dll";
        return false;
    }
    HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_EXACT_SYMBOLS);
    const auto searchPath = cache.wstring() + L";" + pdb.parent_path().wstring();
    if (!SymInitializeW(process, searchPath.c_str(), FALSE)) {
        error = L"DbgHelp SymInitialize failed for dwmcore";
        return false;
    }
    const auto module = SymLoadModuleExW(process, nullptr, path.c_str(), L"dwmcore",
                                         0x180000000ull, info.imageSize, nullptr, 0);
    CoreScan scan;
    const auto enumerated = module && SymEnumSymbolsW(process, module, nullptr, coreCallback, &scan);
    SymCleanup(process);
    if (!enumerated || scan.ambiguous || !scan.rva || scan.rva >= info.imageSize) {
        error = L"Cannot resolve the dwmcore backdrop blur throttle";
        return false;
    }
    config.backdropThrottleRva = scan.rva;
    return true;
}

bool resolveSymbols(Configuration& config, std::wstring& error) {
    const auto path = systemUdwm();
    PdbInfo info;
    if (path.empty() || !readPdbInfo(path, info)) {
        error = L"uDWM.dll does not contain a valid RSDS PDB reference";
        return false;
    }
    config.udwmTimestamp = info.timestamp;
    config.udwmImageSize = info.imageSize;

    wchar_t self[MAX_PATH * 2] {};
    if (!GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)))) {
        error = L"Cannot resolve executable path";
        return false;
    }
    std::filesystem::path cache = std::filesystem::path(self).parent_path() / L"symbols";
    PWSTR programs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT, nullptr, &programs))) {
        error = L"Program Files is unavailable";
        return false;
    }
    const auto directory = std::wstring(programs);
    CoTaskMemFree(programs);
    auto trusted = std::filesystem::weakly_canonical(directory).wstring();
    auto running = std::filesystem::weakly_canonical(self).wstring();
    std::transform(trusted.begin(), trusted.end(), trusted.begin(), towlower);
    std::transform(running.begin(), running.end(), running.begin(), towlower);
    if (running.compare(0, trusted.size(), trusted) != 0 ||
        running.size() <= trusted.size() || running[trusted.size()] != L'\\') {
        wchar_t local[MAX_PATH] {};
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
            error = L"LOCALAPPDATA is unavailable";
            return false;
        }
        cache = std::filesystem::path(local) / L"Riceport" / L"symbols";
    }
    const auto pdb = cache / info.name / info.key / info.name;
    if (!std::filesystem::exists(pdb) && !downloadPdb(pdb, info)) {
        error = L"Cannot obtain the exact Microsoft PDB for the installed uDWM.dll";
        return false;
    }

    HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_EXACT_SYMBOLS);
    const auto searchPath = cache.wstring() + L";" + pdb.parent_path().wstring();
    if (!SymInitializeW(process, searchPath.c_str(), FALSE)) {
        error = L"DbgHelp SymInitialize failed";
        return false;
    }
    const auto module = SymLoadModuleExW(process, nullptr, path.c_str(), L"udwm",
                                         0x180000000ull, info.imageSize, nullptr, 0);
    if (!module) {
        error = L"DbgHelp cannot load the exact uDWM symbols";
        SymCleanup(process);
        return false;
    }
    Scan scan {&config};
    const auto enumerated = SymEnumSymbolsW(process, module, nullptr, symbolCallback, &scan);
    SymCleanup(process);
    if (!enumerated || scan.ambiguous) {
        error = L"uDWM symbols are ambiguous or cannot be enumerated";
        return false;
    }
    for (std::size_t i = 0; i < scan.found.size(); ++i) {
        if (!scan.found[i]) {
            error = L"Required uDWM symbol missing: " + std::to_wstring(i) +
                    L" (enumerated " + std::to_wstring(scan.visited) + L" symbols)";
            for (const auto& candidate: scan.samples)
                error += L"\n  candidate: " + candidate;
            return false;
        }
    }
    const auto hwnd = readHwndOffset(path, config.symbolRvas[IsGhostWindow], info.imageSize);
    if (hwnd == SIZE_MAX || hwnd > 0x800) {
        error = L"Cannot verify the HWND field used by the installed uDWM.dll";
        return false;
    }
    config.hwndOffset = static_cast<std::uint32_t>(hwnd);
    std::wstring coreError;
    if (!resolveCore(config, cache, coreError)) config.backdropThrottleRva = 0;
    return true;
}

} // namespace qs::windows::dwmclip
