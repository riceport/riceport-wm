#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <d3d11.h>
#include <dcomp.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include <qstring.h>

class LiveCapture {
public:
	// Captures a window's own pixels as it draws them, each picture with the size of its content.
	// `arrived` runs on a capture thread whenever a new picture is waiting.
	// The buffers are made at least `room` big, so a window that grows never loses a picture.
	static std::unique_ptr<LiveCapture> start(HWND window, IDXGIDevice* device, SIZE room, std::function<void()> arrived);
	// The same from another thread, as setting a capture up takes longer than a frame: it never holds the caller
	// back. One that cannot be made tells so in failed().
	static std::unique_ptr<LiveCapture> startSoon(HWND window, IDXGIDevice* device, SIZE room, std::function<void()> arrived = {});
	[[nodiscard]] bool failed() const;
	~LiveCapture();
	// Another reader of the same capture, which ends with the last of them. Each reader takes every picture once,
	// and a new one starts with the newest that came, though others took it already.
	[[nodiscard]] std::unique_ptr<LiveCapture> share() const;
	// Some other reader holds it too.
	[[nodiscard]] bool shared() const;
	// Whether a picture that changes something came since this reader last asked. Pictures Windows hands over
	// again unchanged do not count, where Windows tells (11 24H2 and later).
	bool changedSinceAsked();
	// The same, telling also what changed, in the picture's pixels. Left empty when it is not known: all of it.
	bool takeChanges(std::vector<RECT>& changed);
	// For the log: whether Windows tells what changed, and what it told of the newest picture.
	[[nodiscard]] QString changeReport() const;

	LiveCapture(const LiveCapture&) = delete;
	LiveCapture& operator=(const LiveCapture&) = delete;

	// Copies the newest picture into `surface`, making a new surface when the size changed.
	// Returns false when there was no new picture to take.
	// Before copying, reads the alpha of five points near the right and bottom edges of the picture
	// and asks `accept` whether to show it; a picture it refuses is dropped.
	// `padded` tells that the window has grown but still holds its old content, with the space it gained
	// filled with one opaque colour, as Chromium does until it paints at the new size.
	using Accept = std::function<bool(SIZE size, const int (&edges)[5], bool padded)>;
	// With `look`, also tells what the picture holds: nothing at all, one opaque colour, or something drawn.
	enum class Look { Empty, Blank, Drawn };
	// What a picture smaller than its box goes on with past its right and bottom edges. From `Outer` pixels inside
	// the picture to `Inner`, `right` has the picture itself and then one last column, the one to repeat; `bottom`
	// the same with rows. Windows have round corners, which would be repeated as a step, so each row is taken from
	// before they start, unless something narrow lies there, as a scroll bar: that row is taken closer to the edge,
	// though still inside the frame Chromium draws around its page. The first and last `Corner` rows, where the
	// window's own corners reach furthest, are taken from `Deep`.
	struct Borders {
		static constexpr LONG Inner = 6;
		static constexpr LONG Outer = 14;
		static constexpr LONG Beside = 18;
		static constexpr LONG Deep = 24;
		static constexpr LONG Corner = 8;
		// The box it is shown in: for a picture smaller than it they are made again each time, else once for its size.
		SIZE box {};
		Microsoft::WRL::ComPtr<IDCompositionSurface> right;
		Microsoft::WRL::ComPtr<IDCompositionSurface> bottom;
		SIZE size {};
	};
	bool take(IDCompositionDevice* composition, ID3D11DeviceContext* context,
	          Microsoft::WRL::ComPtr<IDCompositionSurface>& surface, SIZE& size, const Accept& accept,
	          Look* look = nullptr, Borders* borders = nullptr);

	// Takes the newest picture only to tell what it holds. Nothing when no new picture arrived.
	std::optional<Look> look(ID3D11DeviceContext* context);
	// The newest picture is there to be taken again, for whoever goes on with the capture.
	void offerAgain();

	// Keeps the newest picture as a texture of its own size, for after the window is gone.
	// False when no new picture arrived or it is empty. An app often paints one flat colour as it quits,
	// so with `last` such a picture does not replace the one already kept.
	bool keep(ID3D11DeviceContext* context, Microsoft::WRL::ComPtr<ID3D11Texture2D>& kept, SIZE& size, bool last);
	// Hands the newest picture to `see` as it came, without copying it nor looking at what it holds. The texture is
	// only good until `see` returns. False when there is none, or, with `filled`, it does not fill its texture; without
	// it, the picture is the top left `size` of the texture.
	bool lend(const std::function<bool(ID3D11Texture2D* picture, SIZE size)>& see, bool filled = true);
	static Microsoft::WRL::ComPtr<IDCompositionSurface> paint(IDCompositionDevice* composition, ID3D11DeviceContext* context,
	                                                          ID3D11Texture2D* kept, SIZE size);

	struct State;

private:
	struct Closer;
	LiveCapture() = default;
	static void setUp(const std::shared_ptr<State>& state, HWND window, IDXGIDevice* device, SIZE room);
	std::shared_ptr<State> state;
	std::shared_ptr<Closer> closer;
	// The serial of the last picture this reader took.
	std::uint64_t taken = 0;
	std::uint64_t changesSeen = 0;
};
