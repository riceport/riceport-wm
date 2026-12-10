#include <qhash.h>
#include <qobject.h>
#include <qtest.h>

#include "focus_model.hpp"

using namespace qs::windows;
using Kind = FocusEffect::Kind;

namespace {

class World final: public FocusWorld {
public:
	[[nodiscard]] FocusFacts facts(FocusId id) const override { return this->windows.value(id); }
	[[nodiscard]] QString activeWorkspace() const override { return this->active; }
	[[nodiscard]] QString activeSpecial() const override { return this->special; }
	[[nodiscard]] FocusId fullscreenOn(const QString& workspace) const override { return this->fullscreen.value(workspace); }
	[[nodiscard]] bool exclusiveLayerOpen() const override { return this->exclusive; }
	[[nodiscard]] bool workspaceEmpty(const QString& workspace) const override {
		for (auto it = this->windows.cbegin(); it != this->windows.cend(); ++it) {
			if (it->mapped && !it->layer && it->workspace == workspace) return false;
		}
		return true;
	}

	void add(FocusId id, const QString& workspace = QStringLiteral("1"), bool floating = false) {
		this->windows.insert(id, {.exists = true, .mapped = true, .floating = floating, .workspace = workspace});
	}
	void layer(FocusId id, LayerInput input) {
		this->windows.insert(id, {.exists = true, .mapped = true, .layer = true, .layerInput = input});
	}
	void remove(FocusId id) { this->windows.remove(id); }

	QHash<FocusId, FocusFacts> windows;
	QString active = QStringLiteral("1");
	QString special;
	QHash<QString, FocusId> fullscreen;
	bool exclusive = false;
};

bool has(const QList<FocusEffect>& effects, Kind kind, FocusId window = 0) {
	for (const auto& effect: effects) {
		if (effect.kind == kind && (window == 0 || effect.window == window)) return true;
	}
	return false;
}

PointerFacts motion(FocusId hovered, qint64 time, double distance = 10) {
	return {.hovered = hovered, .distance = distance, .timeMs = time};
}

} // namespace

class FocusModelTest: public QObject {
	Q_OBJECT;

private slots:
	void newWindowTakesFocus() {
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(2);
		model.mapped(2);
		QCOMPARE(model.focused(), FocusId(2));
		QVERIFY(has(model.takeEffects(), Kind::Focus, 2));
	}

	void newFloatingWindowIsRaised() {
		World world;
		FocusModel model(world);
		world.add(1, QStringLiteral("1"), true);
		model.mapped(1);
		const auto effects = model.takeEffects();
		QVERIFY(has(effects, Kind::Raise, 1));
		QVERIFY(has(effects, Kind::Focus, 1));
	}

	void noInitialFocusAndSilentKeepFocus() {
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(2);
		world.windows[2].noInitialFocus = true;
		model.mapped(2);
		QCOMPARE(model.focused(), FocusId(1));
		world.add(3);
		model.mapped(3, true);
		QCOMPARE(model.focused(), FocusId(1));
	}

	void openingUnderFullscreenFollowsThePolicy() {
		for (int policy: {0, 1, 2}) {
			World world;
			FocusModel model(world);
			model.setOptions({.onFocusUnderFullscreen = policy});
			world.add(1);
			model.mapped(1);
			world.fullscreen.insert(QStringLiteral("1"), 1);
			model.takeEffects();
			world.add(2);
			model.mapped(2);
			const auto effects = model.takeEffects();
			if (policy == 0) {
				QCOMPARE(model.focused(), FocusId(1));
			} else {
				QCOMPARE(model.focused(), FocusId(2));
				QVERIFY(has(effects, policy == 1 ? Kind::TakeFullscreen : Kind::ExitFullscreen));
			}
		}
	}

	void closingTheFocusedWindowFocusesTheLayoutCandidate() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2, 3}) {
			world.add(id);
			model.mapped(id);
		}
		model.unmapped(3, 1, 2);
		world.remove(3);
		QCOMPARE(model.focused(), FocusId(2));
	}

	void focusOnCloseUsesTheWindowUnderTheCursor() {
		World world;
		FocusModel model(world);
		model.setOptions({.focusOnClose = 1});
		for (FocusId id: {1, 2, 3}) {
			world.add(id);
			model.mapped(id);
		}
		model.unmapped(3, 1, 2);
		QCOMPARE(model.focused(), FocusId(1));
	}

	void closingAnotherWindowKeepsFocus() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.takeEffects();
		model.unmapped(1, 0, 0);
		QCOMPARE(model.focused(), FocusId(2));
		QVERIFY(model.takeEffects().isEmpty());
	}

	void closingTheLastWindowRefocusesUnderTheCursorOrClears() {
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		model.unmapped(1, 0, 0);
		world.remove(1);
		QCOMPARE(model.focused(), FocusId(0));
		QVERIFY(has(model.takeEffects(), Kind::Clear));
	}

	void hoverFollowsTheMouseAfterRealMotion() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.takeEffects();
		model.pointerMoved(motion(1, 10'000));
		QCOMPARE(model.focused(), FocusId(2));
		model.pointerMoved(motion(1, 10'016));
		QCOMPARE(model.focused(), FocusId(1));
		const auto effects = model.takeEffects();
		QVERIFY(has(effects, Kind::Focus, 1));
		QVERIFY(!has(effects, Kind::Raise));
	}

	void hoverIsIgnoredWhileAButtonIsHeld() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.pointerMoved({.hovered = 1, .buttonsHeld = true, .distance = 10, .timeMs = 1});
		model.pointerMoved({.hovered = 1, .buttonsHeld = true, .distance = 10, .timeMs = 2});
		model.pointerMoved({.hovered = 1, .dragging = true, .distance = 10, .timeMs = 3});
		QCOMPARE(model.focused(), FocusId(2));
	}

	void followMouseZeroOnlySwitchesBetweenFloatingAndTiled() {
		World world;
		FocusModel model(world);
		model.setOptions({.followMouse = 0, .floatSwitchOverrideFocus = 1});
		world.add(1);
		model.mapped(1);
		world.add(2);
		model.mapped(2);
		model.pointerMoved(motion(1, 1));
		QCOMPARE(model.focused(), FocusId(2));
		world.add(3, QStringLiteral("1"), true);
		model.mapped(3);
		model.pointerMoved(motion(1, 2));
		QCOMPARE(model.focused(), FocusId(1));
	}

	void followMouseThreeNeverFocusesFromThePointer() {
		World world;
		FocusModel model(world);
		model.setOptions({.followMouse = 3});
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.pointerMoved(motion(1, 1));
		model.pointerMoved(motion(1, 2));
		model.clicked(1);
		QCOMPARE(model.focused(), FocusId(2));
	}

	void clickFocusesAndRaises() {
		World world;
		FocusModel model(world);
		model.setOptions({.followMouse = 0});
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.takeEffects();
		model.clicked(1);
		QCOMPARE(model.focused(), FocusId(1));
		QVERIFY(has(model.takeEffects(), Kind::Raise, 1));
	}

	void workspaceSwitchRestoresItsLastFocusedWindow() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.clicked(1);
		world.active = QStringLiteral("2");
		model.workspaceShown(QStringLiteral("2"), 0);
		QCOMPARE(model.focused(), FocusId(0));
		world.active = QStringLiteral("1");
		model.workspaceShown(QStringLiteral("1"), 0);
		QCOMPARE(model.focused(), FocusId(1));
	}

	void movingTheFocusedWindowAndFollowingKeepsItFocused() {
		World world;
		FocusModel model(world);
		world.add(4, QStringLiteral("2"));
		model.mapped(4, true);
		world.add(1);
		model.mapped(1);
		world.active = QStringLiteral("2");
		model.workspaceShown(QStringLiteral("2"), 0);
		world.active = QStringLiteral("1");
		model.workspaceShown(QStringLiteral("1"), 0);
		QCOMPARE(model.focused(), FocusId(1));
		world.windows[1].workspace = QStringLiteral("2");
		world.active = QStringLiteral("2");
		model.workspaceShown(QStringLiteral("2"), 0);
		QCOMPARE(model.focused(), FocusId(1));
		QCOMPARE(model.lastFocusedOn(QStringLiteral("2")), FocusId(1));
	}

	void focusingAWindowOnAHiddenWorkspaceSwitchesToIt() {
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(5, QStringLiteral("2"));
		model.takeEffects();
		model.focusWindow(5);
		auto effects = model.takeEffects();
		QVERIFY(has(effects, Kind::SwitchWorkspace, 5));
		QCOMPARE(model.focused(), FocusId(1));
		world.active = QStringLiteral("2");
		model.workspaceShown(QStringLiteral("2"), 0);
		QCOMPARE(model.focused(), FocusId(5));
	}

	void focusingOutsideTheSpecialWorkspaceClosesIt() {
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(9, QStringLiteral("special:special"));
		world.special = QStringLiteral("special:special");
		model.mapped(9);
		model.takeEffects();
		model.clicked(1);
		QVERIFY(has(model.takeEffects(), Kind::CloseSpecial));
		model.setOptions({.specialFallthrough = true});
		model.clicked(9);
		model.takeEffects();
		model.clicked(1);
		QVERIFY(!has(model.takeEffects(), Kind::CloseSpecial));
	}

	void pointerDoesNotReachBehindTheSpecial() {
		const auto name = QStringLiteral("special:special");
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(8, name);
		world.add(9, name);
		world.special = name;
		model.mapped(8);
		model.mapped(9);
		model.takeEffects();

		model.pointerMoved(motion(1, 10'000));
		model.pointerMoved(motion(1, 10'016));
		QCOMPARE(model.focused(), FocusId(9));
		QVERIFY(model.takeEffects().isEmpty());

		model.pointerMoved(motion(8, 10'032));
		model.pointerMoved(motion(8, 10'048));
		QCOMPARE(model.focused(), FocusId(8));

		// Pinned windows and the ones on another monitor can still take it.
		for (const auto fact: {&FocusFacts::pinned, &FocusFacts::besideSpecial}) {
			world.windows[1].*fact = true;
			model.pointerMoved(motion(8, 10'064));
			model.pointerMoved(motion(1, 10'080));
			QCOMPARE(model.focused(), FocusId(1));
			world.windows[1].*fact = false;
			model.pointerMoved(motion(8, 10'096));
			QCOMPARE(model.focused(), FocusId(8));
		}

		// Nor with the focus lost, nor opening the special with the pointer over a window behind.
		model.specialToggled(true, 1);
		QVERIFY(model.focused() != FocusId(1));

		model.setOptions({.specialFallthrough = true});
		model.pointerMoved(motion(1, 10'112));
		QCOMPARE(model.focused(), FocusId(1));
	}

	void closingInTheSpecialDoesNotFocusBehindIt() {
		const auto name = QStringLiteral("special:special");
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(8, name);
		world.add(9, name);
		world.special = name;
		model.mapped(8);
		model.mapped(9);
		model.setOptions({.focusOnClose = 1});
		world.windows[9].mapped = false;
		model.unmapped(9, 1, 8);
		QVERIFY(model.focused() != FocusId(1));

		// The last one gone, the special closes and the window behind gets the focus.
		model.focusWindow(8);
		world.windows[8].mapped = false;
		model.unmapped(8, 1, 0);
		QCOMPARE(model.focused(), FocusId(1));
	}

	void activationOnlyMarksUrgentUnlessAllowed() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		model.takeEffects();
		model.activationRequested(1);
		QCOMPARE(model.focused(), FocusId(2));
		QVERIFY(has(model.takeEffects(), Kind::Urgent, 1));
		model.setOptions({.focusOnActivate = true});
		model.activationRequested(1);
		QCOMPARE(model.focused(), FocusId(1));
		QVERIFY(has(model.takeEffects(), Kind::WarpCursor, 1));
	}

	void focusCurrentOrLastGoesBackInHistory() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2, 3}) {
			world.add(id);
			model.mapped(id);
		}
		model.clicked(1);
		model.focusCurrentOrLast();
		QCOMPARE(model.focused(), FocusId(3));
		QCOMPARE(model.historyIndex(3), 0);
		QCOMPARE(model.historyIndex(1), 1);
	}

	void exclusiveLayerKeepsTheKeyboardAndGivesItBack() {
		World world;
		FocusModel model(world);
		for (FocusId id: {1, 2}) {
			world.add(id);
			model.mapped(id);
		}
		world.layer(50, LayerInput::Exclusive);
		model.mapped(50);
		QCOMPARE(model.focusedLayer(), FocusId(50));
		world.exclusive = true;
		model.clicked(1);
		QCOMPARE(model.focused(), FocusId(2));
		world.exclusive = false;
		model.unmapped(50, 0, 0);
		world.remove(50);
		QCOMPARE(model.focusedLayer(), FocusId(0));
		QCOMPARE(model.focused(), FocusId(2));
	}

	void noFocusWindowsAreIgnored() {
		World world;
		FocusModel model(world);
		world.add(1);
		model.mapped(1);
		world.add(2);
		world.windows[2].noFocus = true;
		model.mapped(2);
		model.clicked(2);
		QCOMPARE(model.focused(), FocusId(1));
	}
};

QTEST_GUILESS_MAIN(FocusModelTest)
#include "focus_model_test.moc"
