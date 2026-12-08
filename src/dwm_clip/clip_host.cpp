#include "symbols.hpp"

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include <tlhelp32.h>
#include <sddl.h>
#include <shlobj.h>

using namespace qs::windows::dwmclip;

namespace {

struct Handle {
    HANDLE value = nullptr;
    explicit Handle(HANDLE h = nullptr): value(h) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

void log(const std::wstring& message) {
    const auto text = L"[Riceport DWM clip] " + message + L"\n";
    fputws(text.c_str(), stdout);
    OutputDebugStringW(text.c_str());
}

bool enableDebugPrivilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return false;
    Handle owned(token);
    TOKEN_PRIVILEGES privileges {};
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &privileges.Privileges[0].Luid))
        return false;
    SetLastError(ERROR_SUCCESS);
    return AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr) &&
           GetLastError() == ERROR_SUCCESS;
}

DWORD sessionOf(DWORD pid) {
    DWORD session = MAXDWORD;
    return ProcessIdToSessionId(pid, &session) ? session : MAXDWORD;
}

DWORD findDwm(DWORD session) {
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (snapshot.value == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W process {};
    process.dwSize = sizeof(process);
    DWORD found = 0;
    if (Process32FirstW(snapshot.value, &process)) {
        do {
            if (_wcsicmp(process.szExeFile, L"dwm.exe") == 0 &&
                sessionOf(process.th32ProcessID) == session) {
                found = process.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot.value, &process));
    }
    return found;
}

std::wstring fullModulePath() {
    wchar_t file[MAX_PATH * 2] {};
    if (!GetModuleFileNameW(nullptr, file, static_cast<DWORD>(std::size(file)))) return {};
    return (std::filesystem::path(file).parent_path() / L"qs-dwm-clip.dll").wstring();
}

std::wstring filenameOf(const std::wstring& path) {
    return std::filesystem::path(path).filename().wstring();
}

std::uintptr_t remoteModuleBase(DWORD pid, const std::wstring& filename,
                                 const std::wstring& expectedPath = {}) {
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
    if (snapshot.value == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W module {};
    module.dwSize = sizeof(module);
    if (Module32FirstW(snapshot.value, &module)) {
        do {
            if (_wcsicmp(filename.c_str(), module.szModule) == 0 &&
                (expectedPath.empty() || _wcsicmp(expectedPath.c_str(), module.szExePath) == 0))
                return reinterpret_cast<std::uintptr_t>(module.modBaseAddr);
        } while (Module32NextW(snapshot.value, &module));
    }
    return 0;
}

LPTHREAD_START_ROUTINE remoteProc(DWORD pid, FARPROC localProc) {
    HMODULE library = nullptr;
    if (!localProc || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(localProc), &library)) return nullptr;
    wchar_t path[MAX_PATH] {};
    if (!GetModuleFileNameW(library, path, MAX_PATH)) return nullptr;
    const auto remote = remoteModuleBase(pid, filenameOf(path));
    if (!remote) return nullptr;
    const auto offset = reinterpret_cast<std::uintptr_t>(localProc) -
                        reinterpret_cast<std::uintptr_t>(library);
    return reinterpret_cast<LPTHREAD_START_ROUTINE>(remote + offset);
}

bool remoteCall(HANDLE process, LPTHREAD_START_ROUTINE function, void* data,
                DWORD waitMs, DWORD* exitCode, const wchar_t* phase) {
    if (!function) {
        log(std::wstring(phase) + L": remote function address unavailable");
        return false;
    }
    Handle thread(CreateRemoteThread(process, nullptr, 0, function, data, 0, nullptr));
    if (!thread.value) {
        log(std::wstring(phase) + L": CreateRemoteThread failed, Win32=" +
            std::to_wstring(GetLastError()));
        return false;
    }
    const DWORD wait = WaitForSingleObject(thread.value, waitMs);
    if (wait != WAIT_OBJECT_0) {
        log(std::wstring(phase) + L": thread did not complete, wait=" +
            std::to_wstring(wait) + L", Win32=" + std::to_wstring(GetLastError()));
        return false;
    }
    DWORD result = 0;
    if (!GetExitCodeThread(thread.value, &result)) {
        log(std::wstring(phase) + L": GetExitCodeThread failed, Win32=" +
            std::to_wstring(GetLastError()));
        return false;
    }
    if (exitCode) *exitCode = result;
    log(std::wstring(phase) + L": remote thread exit code=" + std::to_wstring(result));
    return true;
}

std::wstring describeDllError(DWORD error) {
    switch (error & FAIL_STAGE_MASK) {
    case FAIL_SESSION: return L"uDWM session validation failed, Win32=" +
                              std::to_wstring(error & 0xffff);
    case FAIL_OWNER: return L"uDWM cannot validate the duplicated Riceport process handle, Win32=" +
                            std::to_wstring(error & 0xffff);
    case FAIL_READY_EVENT: return L"uDWM cannot signal its duplicated ready event, Win32=" +
                                  std::to_wstring(error & 0xffff);
    default: return L"uDWM error=" + std::to_wstring(error);
    }
}

Handle createReadyEvent() {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:(A;;0x00100000;;;WD)(A;;GA;;;SY)(A;;GA;;;BA)",
        SDDL_REVISION_1, &descriptor, nullptr)) return Handle {};
    SECURITY_ATTRIBUTES security {sizeof(security), descriptor, FALSE};
    HANDLE result = CreateEventW(&security, TRUE, FALSE, READY_EVENT);
    LocalFree(descriptor);
    return Handle(result);
}

bool libraryFromProgramFiles(const std::wstring& path) {
    PWSTR programs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT, nullptr, &programs)))
        return false;
    const auto directory = std::wstring(programs);
    CoTaskMemFree(programs);
    auto trusted = std::filesystem::weakly_canonical(directory).wstring();
    auto candidate = std::filesystem::weakly_canonical(path).wstring();
    std::transform(trusted.begin(), trusted.end(), trusted.begin(), towlower);
    std::transform(candidate.begin(), candidate.end(), candidate.begin(), towlower);
    return candidate.size() > trusted.size() &&
           candidate.compare(0, trusted.size(), trusted) == 0 &&
           candidate[trusted.size()] == L'\\';
}

bool windhawkClipEnabled() {
    HKEY registry = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Windhawk\\Engine\\Mods\\local@riceport-dwm-clip", 0,
        KEY_READ | KEY_WOW64_64KEY, &registry) != ERROR_SUCCESS) return false;
    DWORD disabled = 0;
    DWORD length = sizeof(disabled);
    DWORD type = 0;
    const auto result = RegQueryValueExW(registry, L"Disabled", nullptr, &type,
                                          reinterpret_cast<BYTE*>(&disabled), &length);
    RegCloseKey(registry);
    return result == ERROR_SUCCESS && type == REG_DWORD && disabled == 0;
}

bool windhawkClipLoaded(DWORD pid) {
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
    if (snapshot.value == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W module {};
    module.dwSize = sizeof(module);
    if (!Module32FirstW(snapshot.value, &module)) return false;
    do {
        std::wstring name(module.szModule);
        std::transform(name.begin(), name.end(), name.begin(), towlower);
        if (name.find(L"riceport-dwm-clip") != std::wstring::npos) return true;
    } while (Module32NextW(snapshot.value, &module));
    return false;
}

std::uint32_t exportedRva(const std::wstring& dll, const char* name) {
    HMODULE image = LoadLibraryExW(dll.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!image) return 0;
    FARPROC exported = GetProcAddress(image, name);
    const auto rva = exported ? static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(exported) - reinterpret_cast<std::uintptr_t>(image)) : 0;
    FreeLibrary(image);
    return rva;
}

bool writeRemote(HANDLE process, const void* input, SIZE_T size, void** result) {
    auto* memory = VirtualAllocEx(process, nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!memory) return false;
    SIZE_T written = 0;
    if (!WriteProcessMemory(process, memory, input, size, &written) || written != size) {
        VirtualFreeEx(process, memory, 0, MEM_RELEASE);
        return false;
    }
    *result = memory;
    return true;
}

DWORD ownerFromArgument(const wchar_t* text) {
    if (!text || !*text) return 0;
    wchar_t* end = nullptr;
    const auto id = wcstoul(text, &end, 10);
    return end && *end == 0 && id > 0 ? static_cast<DWORD>(id) : 0;
}

bool ownsProcess(DWORD pid) {
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
    if (!process.value || WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT) return false;
    wchar_t file[MAX_PATH] {};
    DWORD len = MAX_PATH;
    if (!QueryFullProcessImageNameW(process.value, 0, file, &len)) return false;
    const auto name = filenameOf(file);
    return _wcsicmp(name.c_str(), L"riceport-wm.exe") == 0 || _wcsicmp(name.c_str(), L"qsw.exe") == 0;
}

bool isElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    Handle holder(token);
    TOKEN_ELEVATION elevation {};
    DWORD length = 0;
    return GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &length) &&
           elevation.TokenIsElevated;
}

int run(bool start, DWORD ownerPid) {
    if (!isElevated()) {
        log(L"The DWM component requires the elevated Riceport helper");
        return 2;
    }
    enableDebugPrivilege();
    const auto session = start ? sessionOf(ownerPid) : sessionOf(GetCurrentProcessId());
    if (session == MAXDWORD || (start && !ownsProcess(ownerPid))) {
        log(L"Invalid shell process or session");
        return 3;
    }
    const auto dwmPid = findDwm(session);
    if (!dwmPid) { log(L"No matching DWM session"); return 4; }
    const auto dll = fullModulePath();
    if (!libraryFromProgramFiles(dll) || !std::filesystem::is_regular_file(dll)) {
        log(L"DLL must be installed beside the host under Program Files");
        return 5;
    }
    if (start && (windhawkClipEnabled() || windhawkClipLoaded(dwmPid))) {
        log(L"Windhawk DWM clip is still enabled or loaded; disable it before enabling native clipping");
        return 6;
    }

    Handle process(OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
                                PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION |
                                PROCESS_DUP_HANDLE,
                                FALSE, dwmPid));
    if (!process.value) {
        log(L"Cannot access DWM: Win32 error " + std::to_wstring(GetLastError()));
        return 7;
    }
    auto remoteLibrary = remoteModuleBase(dwmPid, L"qs-dwm-clip.dll", dll);
    if (!remoteLibrary && !start) return 0;
    if (start && !remoteLibrary) {
        auto* kernel = GetModuleHandleW(L"kernel32.dll");
        auto* load = remoteProc(dwmPid, GetProcAddress(kernel, "LoadLibraryW"));
        void* remotePath = nullptr;
        if (!load || !writeRemote(process.value, dll.c_str(),
                                  (dll.size() + 1) * sizeof(wchar_t), &remotePath)) {
            log(L"Cannot prepare the DWM module loader");
            return 8;
        }
        DWORD status = 0;
        const bool called = remoteCall(process.value, load, remotePath, 15000, &status, L"LoadLibraryW");
        if (called) VirtualFreeEx(process.value, remotePath, 0, MEM_RELEASE);
        remoteLibrary = remoteModuleBase(dwmPid, L"qs-dwm-clip.dll", dll);
        if (!called || !remoteLibrary) {
            log(L"DWM rejected loading the native clipping module");
            return 9;
        }
    }
    const auto rva = exportedRva(dll, start ? "RiceportDwmClipStart" : "RiceportDwmClipStop");
    if (!rva) { log(L"Missing native clipping DLL export"); return 10; }

    void* remoteConfig = nullptr;
    if (start) {
        Configuration config;
        config.ownerPid = ownerPid;
        config.sessionId = session;
        std::wstring error;
        if (!resolveSymbols(config, error)) {
            log(error);
            return 11;
        }
        Handle owner(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | PROCESS_DUP_HANDLE,
                                 FALSE, ownerPid));
        if (!owner.value || WaitForSingleObject(owner.value, 0) != WAIT_TIMEOUT ||
            GetProcessId(owner.value) != ownerPid) {
            log(L"Cannot open or validate Riceport owner handle, Win32=" +
                std::to_wstring(GetLastError()));
            return 14;
        }
        auto event = createReadyEvent();
        if (!event.value || !ResetEvent(event.value)) {
            log(L"Cannot create/reset desktop ready event, Win32=" +
                std::to_wstring(GetLastError()));
            return 15;
        }

        HANDLE ownerRemote = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), owner.value, process.value,
                             &ownerRemote, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | PROCESS_DUP_HANDLE,
                             FALSE, 0)) {
            log(L"Cannot duplicate Riceport owner handle into DWM, Win32=" +
                std::to_wstring(GetLastError()));
            return 16;
        }
        HANDLE eventRemote = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), event.value, process.value,
                             &eventRemote, EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, 0)) {
            const auto code = GetLastError();
            HANDLE recovered = nullptr;
            if (DuplicateHandle(process.value, ownerRemote, GetCurrentProcess(),
                                &recovered, 0, FALSE,
                                DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS) && recovered)
                CloseHandle(recovered);
            log(L"Cannot duplicate ready event into DWM, Win32=" + std::to_wstring(code));
            return 17;
        }
        config.ownerHandle = reinterpret_cast<std::uintptr_t>(ownerRemote);
        config.readyEventHandle = reinterpret_cast<std::uintptr_t>(eventRemote);
        if (!writeRemote(process.value, &config, sizeof(config), &remoteConfig)) {
            log(L"Cannot supply verified symbols to DWM");
            for (auto handle: {ownerRemote, eventRemote}) {
                HANDLE recovered = nullptr;
                if (DuplicateHandle(process.value, handle, GetCurrentProcess(),
                                    &recovered, 0, FALSE,
                                    DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS) && recovered)
                    CloseHandle(recovered);
            }
            return 12;
        }
    }
    DWORD result = 0;
    const bool called = remoteCall(process.value,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(remoteLibrary + rva), remoteConfig, 10000, &result,
        start ? L"RiceportDwmClipStart" : L"RiceportDwmClipStop");
    if (remoteConfig && called) VirtualFreeEx(process.value, remoteConfig, 0, MEM_RELEASE);
    if (!called || result != ERROR_SUCCESS) {
        log(L"Native clipping could not start or stop: " +
            (called ? describeDllError(result) : L"remote thread execution failed"));
        return 13;
    }
    if (!start) {
        Sleep(250);
        auto* kernel = GetModuleHandleW(L"kernel32.dll");
        auto* unload = remoteProc(dwmPid, GetProcAddress(kernel, "FreeLibrary"));
        DWORD unloaded = 0;
        if (!remoteCall(process.value, unload,
                        reinterpret_cast<void*>(remoteLibrary), 10000, &unloaded, L"FreeLibrary") || !unloaded) {
            log(L"Hooks disabled, but DWM retained the library until its next restart");
        }
    }
    log(start ? L"Native DWM clip active" : L"Native DWM clip disabled");
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && _wcsicmp(argv[1], L"--probe") == 0) {
        Configuration config;
        std::wstring error;
        if (!resolveSymbols(config, error)) {
            log(error);
            return 1;
        }
        for (std::size_t i = 0; i < SymbolCount; ++i)
            log(L"uDWM symbol " + std::to_wstring(i) + L" RVA=" +
                std::to_wstring(config.symbolRvas[i]));
        log(L"uDWM HWND offset=" + std::to_wstring(config.hwndOffset));
        log(L"dwmcore backdrop throttle RVA=" + std::to_wstring(config.backdropThrottleRva));
        return 0;
    }
    if (argc == 3 && _wcsicmp(argv[1], L"--start") == 0)
        return run(true, ownerFromArgument(argv[2]));
    if (argc == 2 && _wcsicmp(argv[1], L"--stop") == 0)
        return run(false, 0);
    log(L"Usage: qs-dwm-clip-host.exe --probe | --start <owner-pid> | --stop");
    return 1;
}
