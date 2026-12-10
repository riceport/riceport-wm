#pragma once

#include <functional>
#include <memory>

#include <d3d11.h>
#include <dcomp.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

class LiveCapture {
public:
	// Captures a window's own pixels as it draws them, each picture with the size of its content.
	// `arrived` runs on a capture thread whenever a new picture is waiting.
	// The buffers are made at least `room` big, so a window that grows never loses a picture.
	static std::unique_ptr<LiveCapture> start(HWND window, IDXGIDevice* device, SIZE room, std::function<void()> arrived);
	~LiveCapture();

	LiveCapture(const LiveCapture&) = delete;
	LiveCapture& operator=(const LiveCapture&) = delete;

	// Copies the newest picture into `surface`, making a new surface when the size changed.
	// Returns false when there was no new picture to take.
	// Before copying, reads the alpha of five points near the right and bottom edges of the picture
	// and asks `accept` whether to show it; a picture it refuses is dropped.
	using Accept = std::function<bool(SIZE size, const int (&edges)[5])>;
	bool take(IDCompositionDevice* composition, ID3D11DeviceContext* context,
	          Microsoft::WRL::ComPtr<IDCompositionSurface>& surface, SIZE& size, const Accept& accept);

	struct State;

private:
	LiveCapture() = default;
	std::shared_ptr<State> state;
};
