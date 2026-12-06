#include <qobject.h>
#include <qtest.h>
#include <qtestcase.h>

#include "hypr_animation_styles.hpp"

using qs::windows::hyprLayerMotion;
using qs::windows::hyprWindowMotion;
using qs::windows::hyprWorkspaceAnimatesLeft;
using qs::windows::hyprWorkspaceMotion;

namespace {

const QRectF Monitor(0, 0, 1920, 1080);
const QRectF Window(100, 100, 800, 600);

bool near(const QRectF& a, const QRectF& b) {
	return qAbs(a.x() - b.x()) < 0.01 && qAbs(a.y() - b.y()) < 0.01 && qAbs(a.width() - b.width()) < 0.01
	    && qAbs(a.height() - b.height()) < 0.01;
}

bool near(const QSizeF& a, const QSizeF& b) { return near(QRectF(QPointF(), a), QRectF(QPointF(), b)); }

} // namespace

class HyprAnimationStylesTest: public QObject {
	Q_OBJECT

private slots:
	static void popinGrowsFromItsPercentage() {
		const auto open = hyprWindowMotion(QStringLiteral("popin 80%"), {}, Window, Monitor, false);
		QVERIFY(near(open.from, QRectF(180, 160, 640, 480)));
		QVERIFY(near(open.to, Window));
		QCOMPARE(open.alphaFrom, 0.F);
		QCOMPARE(open.alphaTo, 1.F);

		const auto close = hyprWindowMotion(QStringLiteral("popin 90%"), {}, Window, Monitor, true, 0.8F);
		QVERIFY(near(close.from, Window));
		QVERIFY(near(close.to, QRectF(140, 130, 720, 540)));
		QCOMPARE(close.alphaFrom, 0.8F);
		QCOMPARE(close.alphaTo, 0.F);
	}

	static void noStyleIsPopinFromFivePixels() {
		const auto open = hyprWindowMotion({}, {}, Window, Monitor, false);
		QVERIFY(near(open.from, QRectF(497.5, 397.5, 5, 5)));
		const auto upper = hyprWindowMotion(QStringLiteral("POPIN 50%"), {}, Window, Monitor, false);
		QVERIFY(near(upper.from.size(), QSizeF(400, 300)));
	}

	static void gnomedOpensFromAMiddleLine() {
		QVERIFY(near(hyprWindowMotion(QStringLiteral("gnomed"), {}, Window, Monitor, false).from, QRectF(100, 400, 800, 0)));
		QVERIFY(near(hyprWindowMotion(QStringLiteral("gnome"), {}, Window, Monitor, true).to, QRectF(100, 400, 800, 0)));
	}

	static void slideComesFromTheClosestEdge() {
		const QRectF nearLeft(10, 300, 400, 400);
		QVERIFY(near(hyprWindowMotion(QStringLiteral("slide"), {}, nearLeft, Monitor, false).from, QRectF(-390, 300, 400, 400)));
		const QRectF nearBottom(800, 700, 300, 300);
		QVERIFY(near(hyprWindowMotion(QStringLiteral("slide"), {}, nearBottom, Monitor, true).to, QRectF(800, 1080, 300, 300)));
		QVERIFY(near(hyprWindowMotion(QStringLiteral("slide bottom"), {}, Window, Monitor, false).from, QRectF(100, 1080, 800, 600)));
		QVERIFY(near(hyprWindowMotion(QStringLiteral("slide top"), {}, Window, Monitor, false).from, QRectF(100, -600, 800, 600)));
		QVERIFY(near(hyprWindowMotion(QStringLiteral("slide right"), {}, Window, Monitor, false).from, QRectF(900, 100, 800, 600)));
	}

	static void ruleStyleWins() {
		const auto motion = hyprWindowMotion(QStringLiteral("popin 80%"), QStringLiteral("slide left"), Window, Monitor, false);
		QVERIFY(near(motion.from, QRectF(-700, 100, 800, 600)));
		QVERIFY(near(hyprWindowMotion(QStringLiteral("slide"), QStringLiteral("popin 50%"), Window, Monitor, false).from.size(), QSizeF(400, 300)));
	}

	static void end4SpecialSlidesAndFades() {
		const auto in = hyprWorkspaceMotion(QStringLiteral("slidevert"), Monitor.size(), 0, true, true, true);
		QCOMPARE(in.offsetFrom, QPointF(0, 1080));
		QCOMPARE(in.offsetTo, QPointF());
		QCOMPARE(in.alphaFrom, 0.F);
		QCOMPARE(in.alphaTo, 1.F);

		const auto out = hyprWorkspaceMotion(QStringLiteral("slidevert"), Monitor.size(), 0, false, false, true);
		QCOMPARE(out.offsetTo, QPointF(0, 1080));
		QCOMPARE(out.alphaFrom, 1.F);
		QCOMPARE(out.alphaTo, 0.F);
	}

	static void caelestiaSpecialMovesFifteenPercent() {
		const auto in = hyprWorkspaceMotion(QStringLiteral("slidefadevert 15%"), Monitor.size(), 0, true, true, true);
		QCOMPARE(in.offsetFrom, QPointF(0, 162));
		QCOMPARE(in.alphaFrom, 0.F);
		const auto out = hyprWorkspaceMotion(QStringLiteral("slidefadevert 15%"), Monitor.size(), 0, false, false, true);
		QCOMPARE(out.offsetTo, QPointF(0, 162));
		QCOMPARE(out.alphaTo, 0.F);
	}

	static void workspaceStyles() {
		const auto slideIn = hyprWorkspaceMotion(QStringLiteral("slide"), Monitor.size(), 20, true, true, false);
		QCOMPARE(slideIn.offsetFrom, QPointF(1940, 0));
		QCOMPARE(slideIn.alphaFrom, 1.F);
		const auto slideOut = hyprWorkspaceMotion(QStringLiteral("slide"), Monitor.size(), 20, false, true, false);
		QCOMPARE(slideOut.offsetTo, QPointF(-1940, 0));

		const auto noStyle = hyprWorkspaceMotion({}, Monitor.size(), 0, true, false, false);
		QCOMPARE(noStyle.offsetFrom, QPointF(-1920, 0));

		const auto fadeOut = hyprWorkspaceMotion(QStringLiteral("slidefade 20%"), Monitor.size(), 0, false, false, false);
		QCOMPARE(fadeOut.offsetTo, QPointF(384, 0));
		QCOMPARE(fadeOut.alphaTo, 0.F);

		const auto fade = hyprWorkspaceMotion(QStringLiteral("fade"), Monitor.size(), 0, true, true, false);
		QCOMPARE(fade.offsetFrom, QPointF());
		QCOMPARE(fade.alphaFrom, 0.F);

		const auto top = hyprWorkspaceMotion(QStringLiteral("slide top"), Monitor.size(), 0, true, true, false);
		QCOMPARE(top.offsetFrom, QPointF(0, -1080));
		const auto half = hyprWorkspaceMotion(QStringLiteral("slidevert 50%"), Monitor.size(), 0, true, true, false);
		QCOMPARE(half.offsetFrom, QPointF(0, 540));
	}

	static void workspaceDirection() {
		QVERIFY(hyprWorkspaceAnimatesLeft(3, 2, 1, 10, false));
		QVERIFY(!hyprWorkspaceAnimatesLeft(2, 3, 1, 10, false));
		QVERIFY(hyprWorkspaceAnimatesLeft(10, 1, 1, 10, false));
		QVERIFY(!hyprWorkspaceAnimatesLeft(10, 1, 1, 10, true));
		QVERIFY(hyprWorkspaceAnimatesLeft(1, 10, 1, 10, true));
	}

	static void layerSlideUsesTheNearestEdge() {
		const auto bar = hyprLayerMotion(QStringLiteral("slide"), QRectF(0, 0, 1920, 40), Monitor, true);
		QVERIFY(near(bar.from, QRectF(0, -40, 1920, 40)));
		QCOMPARE(bar.alphaFrom, 0.F);
		const auto side = hyprLayerMotion(QStringLiteral("slide"), QRectF(1520, 0, 400, 1080), Monitor, false, 1.F);
		QVERIFY(near(side.to, QRectF(1920, 0, 400, 1080)));
		QCOMPARE(side.alphaTo, 0.F);
		const auto forced = hyprLayerMotion(QStringLiteral("slide left"), QRectF(1520, 0, 400, 1080), Monitor, true);
		QVERIFY(near(forced.from, QRectF(-400, 0, 400, 1080)));
	}

	static void layerPopinAndFade() {
		const auto popin = hyprLayerMotion(QStringLiteral("popin 50%"), QRectF(100, 100, 400, 200), Monitor, true);
		QVERIFY(near(popin.from, QRectF(200, 150, 200, 100)));
		QCOMPARE(popin.alphaFrom, 0.F);
		const auto fade = hyprLayerMotion({}, QRectF(100, 100, 400, 200), Monitor, false, 0.5F);
		QCOMPARE(fade.from, fade.to);
		QCOMPARE(fade.alphaFrom, 0.5F);
		QCOMPARE(fade.alphaTo, 0.F);
	}
};

QTEST_GUILESS_MAIN(HyprAnimationStylesTest)
#include "hypr_animation_styles_test.moc"
