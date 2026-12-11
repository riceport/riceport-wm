#pragma once

#include <qlist.h>
#include <qtypes.h>

namespace qs::windows {

struct LayerWindow {
	quintptr id = 0;
	bool topmost = false;
	// A plain window that is seen: a topmost one found below it has sunk out of the band, whatever its mark says.
	bool covers = false;
};

struct LayerMove {
	quintptr id = 0;
	quintptr after = 0;

	[[nodiscard]] bool operator==(const LayerMove& other) const = default;
};

[[nodiscard]] QList<LayerMove>
planLayers(const QList<LayerWindow>& current, quintptr anchor, const QList<quintptr>& chain);

}
