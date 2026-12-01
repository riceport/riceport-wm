#pragma once

#include <limits>

#include <qnumeric.h>
#include <qpoint.h>
#include <qrect.h>
#include <qtypes.h>

#include "tiling_layout.hpp"

namespace qs::windows::tiling {

// DWM's oversized-tile clip trims the right and bottom edges only. A window
// centered inside its tile cannot use that clip: the visible portion would
// overhang the left/top edges and leave an empty strip on the opposite side.
[[nodiscard]] inline bool canClipOversizedTile(const QRect& frame, const QRect& tile, int tolerance = 2) {
	if (!frame.isValid() || !tile.isValid()) return false;
	return qAbs(frame.left() - tile.left()) <= tolerance
	    && qAbs(frame.top() - tile.top()) <= tolerance
	    && (frame.width() > tile.width() + tolerance || frame.height() > tile.height() + tolerance);
}

[[nodiscard]] inline QRect
floatingToggleFrame(const QRect& tile, QSize size, const QRect& work, qreal dpr) {
	if (work.isValid()) size = size.boundedTo(work.size());

	const auto tolerance = qMax(1, qRound(5 * dpr));
	if (qAbs(size.width() - tile.width()) < tolerance && qAbs(size.height() - tile.height()) < tolerance) {
		const auto step = qMax(1, qRound(10 * dpr));
		const auto adjusted = [step](int length, int limit) {
			return length + step <= limit ? length + step : qMax(1, length - step);
		};
		if (work.isValid()) {
			size = QSize(adjusted(size.width(), work.width()), adjusted(size.height(), work.height()));
		} else {
			size += QSize(step, step);
		}
	}

	auto frame = QRect(QPoint(), size.expandedTo(QSize(1, 1)));
	frame.moveCenter(tile.center());
	if (work.isValid()) {
		frame.moveLeft(qBound(work.left(), frame.left(), work.right() + 1 - frame.width()));
		frame.moveTop(qBound(work.top(), frame.top(), work.bottom() + 1 - frame.height()));
	}
	return frame;
}

[[nodiscard]] inline LayoutEngine::Id
cursorInsertionTarget(const LayoutEngine& layout, const QPoint& cursor) {
	auto chosen = LayoutEngine::Id(0);
	auto closest = std::numeric_limits<qint64>::max();

	for (auto id: layout.ids()) {
		if (layout.isHidden(id) || layout.isParked(id)) continue;
		auto box = layout.box(id);
		if (!box.isValid()) continue;

		auto dx = qint64(0);
		if (cursor.x() < box.left()) dx = qint64(box.left()) - cursor.x();
		else if (cursor.x() > box.right()) dx = qint64(cursor.x()) - box.right();
		auto dy = qint64(0);
		if (cursor.y() < box.top()) dy = qint64(box.top()) - cursor.y();
		else if (cursor.y() > box.bottom()) dy = qint64(cursor.y()) - box.bottom();

		auto distance = dx * dx + dy * dy;
		if (distance < closest) {
			chosen = id;
			closest = distance;
			if (distance == 0) break;
		}
	}
	return chosen;
}

}
