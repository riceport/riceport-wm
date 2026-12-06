#pragma once

#include <cstdint>

#include <windows.h>

namespace qs::windows::park32 {

inline constexpr std::uint32_t MAGIC = 0x50415233;
inline constexpr ULONG_PTR COPYDATA_TAG = 0x52503332;
inline constexpr int MAX_FAMILY = 16;
inline constexpr const wchar_t* WINDOW_CLASS = L"RiceportPark32Bridge";
inline constexpr const wchar_t* MUTEX_NAME = L"Local\\RiceportPark32Bridge";
inline constexpr const wchar_t* HOST_NAME = L"riceport-park32.exe";
inline constexpr const wchar_t* DLL_NAME = L"qs-window-park32.dll";

enum class Op : std::uint32_t {
	Hook = 1,
	SetSink = 2,
	SetTrace = 3,
	WantFamily = 4,
	Forget = 5,
	Release = 6,
	Active = 7,
	Answer = 8,
};

struct Request {
	std::uint32_t magic = MAGIC;
	Op op = Op::Hook;
	std::int64_t a = 0;
	std::int64_t b = 0;
	std::int64_t c = 0;
	std::int64_t d = 0;
	std::int32_t count = 0;
	std::uint32_t family[MAX_FAMILY] {};
};

static_assert(sizeof(Request) == 112);

} // namespace qs::windows::park32
