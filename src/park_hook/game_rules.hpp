#pragma once

#include <windows.h>

#include <cwchar>
#include <cwctype>
#include <iterator>

namespace qs::windows::games {

inline constexpr const wchar_t* LIBRARY_FOLDERS[] = {
    L"\\steamapps\\common\\",
    L"\\epic games\\",
    L"\\riot games\\",
    L"\\ea games\\",
    L"\\origin games\\",
    L"\\ubisoft game launcher\\games\\",
    L"\\ubisoft\\ubisoft game launcher\\games\\",
    L"\\gog galaxy\\games\\",
    L"\\gog games\\",
    L"\\xboxgames\\",
    L"\\battle.net\\",
    L"\\blizzard entertainment\\",
    L"\\rockstar games\\",
    L"\\roblox\\versions\\",
    L"\\riot client\\",
    L"\\minecraft\\runtime\\",
    L"\\itch\\apps\\",
    L"\\amazon games\\library\\",
};

inline void lowered(const wchar_t* text, wchar_t* out, size_t size) {
	size_t i = 0;
	for (; text[i] != 0 && i + 1 < size; i++) out[i] = static_cast<wchar_t>(std::towlower(text[i]));
	out[i] = 0;
}

inline bool inGameLibrary(const wchar_t* path) {
	wchar_t lower[MAX_PATH * 2] {};
	lowered(path, lower, std::size(lower));
	for (const auto* folder: LIBRARY_FOLDERS) {
		if (std::wcsstr(lower, folder) != nullptr) return true;
	}
	return false;
}

inline bool knownToGameBar(const wchar_t* path) {
	HKEY children = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"System\\GameConfigStore\\Children", 0, KEY_READ, &children)
	    != ERROR_SUCCESS)
		return false;
	auto found = false;
	wchar_t name[128] {};
	for (DWORD index = 0; !found; index++) {
		DWORD nameSize = static_cast<DWORD>(std::size(name));
		if (RegEnumKeyExW(children, index, name, &nameSize, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
			break;
		wchar_t matched[MAX_PATH * 2] {};
		DWORD size = sizeof(matched) - sizeof(wchar_t);
		if (RegGetValueW(children, name, L"MatchedExeFullPath", RRF_RT_REG_SZ, nullptr, matched, &size)
		        == ERROR_SUCCESS
		    && _wcsicmp(matched, path) == 0)
			found = true;
	}
	RegCloseKey(children);
	return found;
}

inline const wchar_t* fileName(const wchar_t* path) {
	const auto* slash = std::wcsrchr(path, L'\\');
	return slash != nullptr ? slash + 1 : path;
}

} // namespace qs::windows::games
