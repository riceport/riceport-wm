#include "hypr_animation_styles.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>

#include <qlist.h>
#include <qstringlist.h>

namespace qs::windows {

namespace {

QStringList words(const QString& style) {
	QStringList out {QString()};
	for (const auto c: style) {
		if (c.isSpace()) out.append(QString());
		else out.last().append(c);
	}
	return out;
}

QString word(const QStringList& list, qsizetype index) { return index < list.size() ? list.at(index) : QString(); }

std::optional<int> leadingInt(const QString& text) {
	const auto trimmed = text.trimmed();
	qsizetype end = 0;
	if (end < trimmed.size() && (trimmed.at(end) == '+' || trimmed.at(end) == '-')) ++end;
	const auto digitsStart = end;
	while (end < trimmed.size() && trimmed.at(end).isDigit()) ++end;
	if (end == digitsStart) return std::nullopt;
	bool ok = false;
	const auto value = trimmed.left(end).toInt(&ok);
	return ok ? std::optional<int>(value) : std::nullopt;
}

float percentFromLastWord(const QString& style) {
	if (!style.contains('%')) return 0.F;
	const auto space = style.lastIndexOf(' ');
	if (space < 0) return 0.F;
	const auto part = style.mid(space);
	return static_cast<float>(leadingInt(part.left(part.size() - 1)).value_or(0)) / 100.F;
}

float windowPercent(const QString& style, bool ignoreLeadingPercentage) {
	if (ignoreLeadingPercentage && style.startsWith('%')) return 0.F;
	return percentFromLastWord(style);
}

QSizeF popinSize(const QSizeF& goal, float percent) {
	const auto clampAxis = [](double value, double limit) { return std::max(std::min(std::max(value, 5.0), limit), std::min(5.0, limit)); };
	return {clampAxis(goal.width() * percent, goal.width()), clampAxis(goal.height() * percent, goal.height())};
}

void windowPopin(HyprViewMotion& motion, bool close, float percent) {
	const auto goal = motion.to;
	const auto size = popinSize(goal.size(), percent);
	const QRectF end(goal.center() - QPointF(size.width() / 2, size.height() / 2), size);
	if (close) motion.to = end;
	else motion.from = end;
}

void windowGnomed(HyprViewMotion& motion, bool close) {
	const auto goal = motion.to;
	const QRectF line(goal.x(), goal.y() + (goal.height() / 2), goal.width(), 0);
	if (close) motion.to = line;
	else motion.from = line;
}

void windowSlide(HyprViewMotion& motion, const QRectF& monitor, const QString& force, bool close) {
	const auto goal = motion.to;
	motion.from.setSize(goal.size());
	motion.to.setSize(goal.size());

	QPointF offset;
	if (!force.isEmpty()) {
		if (force == QStringLiteral("bottom")) offset = {goal.x(), monitor.y() + monitor.height()};
		else if (force == QStringLiteral("left")) offset = goal.topLeft() - QPointF(goal.width(), 0);
		else if (force == QStringLiteral("right")) offset = goal.topLeft() + QPointF(goal.width(), 0);
		else offset = {goal.x(), monitor.y() - goal.height()};
	} else {
		const auto mid = goal.topLeft() + QPointF(goal.width() / 2, goal.height() / 2);
		const std::array<float, 4> distances = {
		    static_cast<float>(mid.y() - monitor.y()),
		    static_cast<float>(monitor.x() + monitor.width() - mid.x()),
		    static_cast<float>(monitor.y() + monitor.height() - mid.y()),
		    static_cast<float>(mid.x() - monitor.x()),
		};
		const auto least = std::min({distances[0], distances[1], distances[2], distances[3]});
		if (least == distances[2]) offset = {goal.x(), monitor.y() + monitor.height()};
		else if (least == distances[3]) offset = goal.topLeft() - QPointF(goal.width(), 0);
		else if (least == distances[1]) offset = goal.topLeft() + QPointF(goal.width(), 0);
		else offset = {goal.x(), monitor.y() - goal.height()};
	}

	if (close) motion.to.moveTopLeft(offset);
	else motion.from.moveTopLeft(offset);
}

int forcedLayerEdge(const QString& style) {
	const auto list = words(style);
	if (list.size() <= 1) return -1;
	const auto& edge = list.at(1);
	if (edge == QStringLiteral("top")) return 0;
	if (edge == QStringLiteral("bottom")) return 1;
	if (edge == QStringLiteral("left")) return 2;
	if (edge == QStringLiteral("right")) return 3;
	return -1;
}

void layerSlide(HyprViewMotion& motion, const QRectF& layer, const QRectF& monitor, const QString& style, bool in) {
	const auto middle = layer.center();
	const std::array<QPointF, 4> edges = {
	    monitor.topLeft() + QPointF(monitor.width() / 2, 0),
	    monitor.topLeft() + QPointF(monitor.width() / 2, monitor.height()),
	    monitor.topLeft() + QPointF(0, monitor.height()),
	    monitor.topLeft() + QPointF(monitor.width(), monitor.height() / 2),
	};

	auto leader = forcedLayerEdge(style);
	if (leader == -1) {
		auto closest = std::numeric_limits<float>::max();
		for (int i = 0; i < 4; ++i) {
			const auto delta = middle - edges.at(i);
			const auto distance = static_cast<float>(std::hypot(delta.x(), delta.y()));
			if (distance < closest) {
				leader = i;
				closest = distance;
			}
		}
	}

	QPointF before;
	switch (leader) {
	case 0: before = {layer.x(), monitor.y() - layer.height()}; break;
	case 1: before = {layer.x(), monitor.y() + monitor.height()}; break;
	case 2: before = {monitor.x() - layer.width(), layer.y()}; break;
	case 3: before = {monitor.x() + monitor.width(), layer.y()}; break;
	default: return;
	}

	if (in) motion.from.moveTopLeft(before);
	else motion.to.moveTopLeft(before);
}

void layerPopin(HyprViewMotion& motion, const QRectF& layer, const QString& style, bool in) {
	const auto percent = percentFromLastWord(style);
	const QSizeF size(std::max(layer.width() * percent, 5.0), std::max(layer.height() * percent, 5.0));
	const QRectF small(layer.topLeft() + QPointF((layer.width() - size.width()) / 2, (layer.height() - size.height()) / 2), size);
	motion.alphaFrom = in ? 0.F : 1.F;
	motion.alphaTo = in ? 1.F : 0.F;
	if (in) motion.from = small;
	else motion.to = small;
}

} // namespace

HyprViewMotion hyprWindowMotion(
    const QString& style,
    const QString& ruleStyle,
    const QRectF& window,
    const QRectF& monitor,
    bool close,
    float alpha
) {
	HyprViewMotion motion {.from = window, .to = window, .alphaFrom = close ? alpha : 0.F, .alphaTo = close ? 0.F : 1.F};

	if (!ruleStyle.isEmpty()) {
		if (ruleStyle.startsWith(QStringLiteral("slide"))) windowSlide(motion, monitor, word(words(ruleStyle), 1), close);
		else if (ruleStyle == QStringLiteral("gnomed") || ruleStyle == QStringLiteral("gnome")) windowGnomed(motion, close);
		else windowPopin(motion, close, windowPercent(ruleStyle, false));
		return motion;
	}

	const auto lower = style.toLower();
	const auto list = words(lower);
	if (word(list, 0) == QStringLiteral("slide")) windowSlide(motion, monitor, word(list, 1), close);
	else if (word(list, 0) == QStringLiteral("gnomed") || word(list, 0) == QStringLiteral("gnome")) windowGnomed(motion, close);
	else windowPopin(motion, close, windowPercent(lower, true));
	return motion;
}

HyprViewMotion hyprLayerMotion(const QString& style, const QRectF& layer, const QRectF& monitor, bool in, float alpha) {
	HyprViewMotion motion {.from = layer, .to = layer, .alphaFrom = in ? 0.F : alpha, .alphaTo = in ? 1.F : 0.F};
	if (style.startsWith(QStringLiteral("slide"))) {
		if (monitor.isEmpty()) {
			motion.alphaFrom = in ? 1.F : 0.F;
			motion.alphaTo = in ? 1.F : 0.F;
			return motion;
		}
		layerSlide(motion, layer, monitor, style, in);
	} else if (style.startsWith(QStringLiteral("popin"))) {
		layerPopin(motion, layer, style, in);
	}
	return motion;
}

HyprWorkspaceMotion hyprWorkspaceMotion(
    const QString& style,
    const QSizeF& monitor,
    double workspaceGap,
    bool in,
    bool left,
    bool special
) {
	HyprWorkspaceMotion motion;
	float movePercent = 100.F;
	auto vertical = style.startsWith(QStringLiteral("slidevert")) || style.startsWith(QStringLiteral("slidefadevert"));

	const auto list = words(style);
	if (list.size() > 1) {
		const auto& direction = list.at(1);
		if (direction == QStringLiteral("top")) {
			left = false;
			vertical = true;
		} else if (direction == QStringLiteral("bottom")) {
			left = true;
			vertical = true;
		} else if (direction == QStringLiteral("left")) {
			left = false;
			vertical = false;
		} else if (direction == QStringLiteral("right")) {
			left = true;
			vertical = false;
		}
	}

	const auto& last = list.last();
	if (last.endsWith('%')) {
		if (const auto value = leadingInt(last.left(last.size() - 1))) movePercent = static_cast<float>(*value);
	}
	const auto share = static_cast<double>(movePercent) / 100.0;

	if (style.startsWith(QStringLiteral("slidefade"))) {
		const auto distance = vertical ? QPointF(0, monitor.height() * share) : QPointF(monitor.width() * share, 0);
		if (in) {
			motion = {.offsetFrom = left ? distance : -distance, .offsetTo = {}, .alphaFrom = 0.F, .alphaTo = 1.F};
		} else {
			motion = {.offsetFrom = {}, .offsetTo = left ? -distance : distance, .alphaFrom = 1.F, .alphaTo = 0.F};
		}
	} else if (style == QStringLiteral("fade")) {
		motion = {.offsetFrom = {}, .offsetTo = {}, .alphaFrom = in ? 0.F : 1.F, .alphaTo = in ? 1.F : 0.F};
	} else {
		const auto distance = vertical ? QPointF(0, (monitor.height() + workspaceGap) * share)
		                               : QPointF((monitor.width() + workspaceGap) * share, 0);
		if (in) motion = {.offsetFrom = left ? distance : -distance, .offsetTo = {}, .alphaFrom = 1.F, .alphaTo = 1.F};
		else motion = {.offsetFrom = {}, .offsetTo = left ? -distance : distance, .alphaFrom = 1.F, .alphaTo = 1.F};
	}

	if (special) {
		motion.alphaFrom = in ? 0.F : 1.F;
		motion.alphaTo = in ? 1.F : 0.F;
	}
	return motion;
}

bool hyprWorkspaceAnimatesLeft(int newId, int oldId, int lowestId, int highestId, bool wraparound) {
	const auto wraps = wraparound && std::min(newId, oldId) == lowestId && std::max(newId, oldId) == highestId;
	return wraps != (newId > oldId);
}

} // namespace qs::windows
