#include <windows.h>
#include <shellapi.h>

#include <cwchar>
#include <string>

namespace {

constexpr UINT_PTR ACTIVATE_TIMER = 1;
constexpr UINT_PTR CLOSE_TIMER = 2;

std::wstring gTitle = L"focus-probe";
bool gActive = false;

COLORREF colorFor(const std::wstring& title) {
	unsigned hash = 2166136261U;
	for (auto ch: title) hash = (hash ^ static_cast<unsigned>(ch)) * 16777619U;
	return RGB(64 + (hash & 0x7f), 64 + ((hash >> 8) & 0x7f), 64 + ((hash >> 16) & 0x7f));
}

void paint(HWND hwnd) {
	PAINTSTRUCT ps {};
	auto* dc = BeginPaint(hwnd, &ps);
	RECT rect {};
	GetClientRect(hwnd, &rect);
	auto* brush = CreateSolidBrush(gActive ? RGB(30, 30, 30) : colorFor(gTitle));
	FillRect(dc, &rect, brush);
	DeleteObject(brush);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, gActive ? RGB(120, 255, 120) : RGB(255, 255, 255));
	auto* font = CreateFontW(48, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
	                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
	auto* old = SelectObject(dc, font);
	auto text = gTitle + (gActive ? L"\nFOCO" : L"");
	DrawTextW(dc, text.c_str(), -1, &rect, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
	SelectObject(dc, old);
	DeleteObject(font);
	EndPaint(hwnd, &ps);
}

LRESULT CALLBACK proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_ACTIVATE:
		gActive = LOWORD(wParam) != WA_INACTIVE;
		InvalidateRect(hwnd, nullptr, FALSE);
		break;
	case WM_PAINT: paint(hwnd); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_TIMER:
		if (wParam == ACTIVATE_TIMER) {
			KillTimer(hwnd, ACTIVATE_TIMER);
			SetForegroundWindow(hwnd);
			FLASHWINFO flash {.cbSize = sizeof(FLASHWINFO), .hwnd = hwnd, .dwFlags = FLASHW_TRAY, .uCount = 3, .dwTimeout = 0};
			FlashWindowEx(&flash);
		} else if (wParam == CLOSE_TIMER) {
			DestroyWindow(hwnd);
		}
		return 0;
	case WM_DESTROY: PostQuitMessage(0); return 0;
	default: break;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

HWND findTitled(const std::wstring& title) { return FindWindowW(L"RiceportFocusProbe", title.c_str()); }

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
	int argc = 0;
	auto** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	UINT activateAfter = 0;
	UINT closeAfter = 0;
	std::wstring ownerTitle;
	for (int i = 1; i + 1 < argc; i += 2) {
		const std::wstring key = argv[i];
		const std::wstring value = argv[i + 1];
		if (key == L"--title") gTitle = value;
		else if (key == L"--activate-after") activateAfter = static_cast<UINT>(std::wcstoul(value.c_str(), nullptr, 10));
		else if (key == L"--close-after") closeAfter = static_cast<UINT>(std::wcstoul(value.c_str(), nullptr, 10));
		else if (key == L"--owner") ownerTitle = value;
	}

	WNDCLASSEXW cls {.cbSize = sizeof(WNDCLASSEXW)};
	cls.lpfnWndProc = proc;
	cls.hInstance = instance;
	cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	cls.lpszClassName = L"RiceportFocusProbe";
	RegisterClassExW(&cls);

	HWND owner = ownerTitle.empty() ? nullptr : findTitled(ownerTitle);
	const DWORD style = owner != nullptr ? WS_POPUP | WS_CAPTION | WS_SYSMENU : WS_OVERLAPPEDWINDOW;
	auto* hwnd = CreateWindowExW(0, cls.lpszClassName, gTitle.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, 640, 420,
	                             owner, nullptr, instance, nullptr);
	if (hwnd == nullptr) return 1;
	ShowWindow(hwnd, SW_SHOWNORMAL);
	if (activateAfter > 0) SetTimer(hwnd, ACTIVATE_TIMER, activateAfter, nullptr);
	if (closeAfter > 0) SetTimer(hwnd, CLOSE_TIMER, closeAfter, nullptr);

	MSG msg {};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	return 0;
}
