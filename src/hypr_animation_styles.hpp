#pragma once

#include <qpoint.h>
#include <qrect.h>
#include <qsize.h>
#include <qstring.h>

namespace qs::windows {

struct HyprViewMotion {
	QRectF from;
	QRectF to;
	float alphaFrom = 0.F;
	float alphaTo = 1.F;
};

struct HyprWorkspaceMotion {
	QPointF offsetFrom;
	QPointF offsetTo;
	float alphaFrom = 1.F;
	float alphaTo = 1.F;
};

[[nodiscard]] HyprViewMotion hyprWindowMotion(
    const QString& style,
    const QString& ruleStyle,
    const QRectF& window,
    const QRectF& monitor,
    bool close,
    float alpha = 1.F
);

[[nodiscard]] HyprViewMotion hyprLayerMotion(
    const QString& style,
    const QRectF& layer,
    const QRectF& monitor,
    bool in,
    float alpha = 1.F
);

[[nodiscard]] HyprWorkspaceMotion hyprWorkspaceMotion(
    const QString& style,
    const QSizeF& monitor,
    double workspaceGap,
    bool in,
    bool left,
    bool special
);

[[nodiscard]] bool hyprWorkspaceAnimatesLeft(int newId, int oldId, int lowestId, int highestId, bool wraparound);

} // namespace qs::windows
