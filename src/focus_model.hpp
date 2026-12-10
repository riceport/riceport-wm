#pragma once

#include <optional>

#include <qhash.h>
#include <qlist.h>
#include <qstring.h>
#include <qtypes.h>

namespace qs::windows {

using FocusId = quint64;

struct FocusOptions {
	int followMouse = 1;
	double followMouseThreshold = 0;
	bool mouseRefocus = true;
	int floatSwitchOverrideFocus = 1;
	int focusOnClose = 0;
	bool specialFallthrough = false;
	bool focusOnActivate = false;
	int onFocusUnderFullscreen = 2;
	bool noWarps = false;
};

enum class LayerInput : quint8 { None, Exclusive, OnDemand };

struct FocusFacts {
	bool exists = false;
	bool mapped = false;
	bool floating = false;
	bool pinned = false;
	bool layer = false;
	LayerInput layerInput = LayerInput::None;
	bool besideSpecial = false; // on another monitor than the open special
	QString workspace;
	bool noFocus = false;
	bool noInitialFocus = false;
	bool noFollowMouse = false;
	std::optional<bool> focusOnActivate;
	bool suppressActivate = false;
};

class FocusWorld {
public:
	FocusWorld() = default;
	virtual ~FocusWorld() = default;
	FocusWorld(const FocusWorld&) = delete;
	FocusWorld& operator=(const FocusWorld&) = delete;
	FocusWorld(FocusWorld&&) = delete;
	FocusWorld& operator=(FocusWorld&&) = delete;

	[[nodiscard]] virtual FocusFacts facts(FocusId id) const = 0;
	[[nodiscard]] virtual QString activeWorkspace() const = 0;
	[[nodiscard]] virtual QString activeSpecial() const = 0;
	[[nodiscard]] virtual FocusId fullscreenOn(const QString& workspace) const = 0;
	[[nodiscard]] virtual bool exclusiveLayerOpen() const = 0;
	[[nodiscard]] virtual bool workspaceEmpty(const QString& workspace) const = 0;
};

struct FocusEffect {
	enum class Kind : quint8 {
		Focus,
		FocusLayer,
		Clear,
		Raise,
		WarpCursor,
		SwitchWorkspace,
		CloseSpecial,
		ExitFullscreen,
		TakeFullscreen,
		Urgent,
	};
	Kind kind = Kind::Focus;
	FocusId window = 0;
	FocusId other = 0;
	QString workspace;

	bool operator==(const FocusEffect& other) const = default;
};

struct PointerFacts {
	FocusId hovered = 0;
	bool buttonsHeld = false;
	bool dragging = false;
	double distance = 0;
	qint64 timeMs = 0;
};

class FocusModel {
public:
	explicit FocusModel(const FocusWorld& world): world(world) {}

	void setOptions(const FocusOptions& options) { this->mOptions = options; }
	[[nodiscard]] const FocusOptions& options() const { return this->mOptions; }

	[[nodiscard]] FocusId focused() const { return this->mFocused; }
	[[nodiscard]] FocusId focusedLayer() const { return this->mFocusedLayer; }
	[[nodiscard]] const QList<FocusId>& history() const { return this->mHistory; }
	[[nodiscard]] int historyIndex(FocusId id) const;
	[[nodiscard]] FocusId lastFocusedOn(const QString& workspace) const;
	// What workspaceShown would focus on that workspace.
	[[nodiscard]] FocusId candidateFor(const QString& workspace, FocusId underCursor) const;

	void mapped(FocusId id, bool silent = false);
	void unmapped(FocusId id, FocusId underCursor, FocusId layoutCandidate);
	void pointerMoved(const PointerFacts& pointer);
	void clicked(FocusId hovered);
	void workspaceShown(const QString& workspace, FocusId underCursor);
	void specialToggled(bool open, FocusId underCursor);
	void activationRequested(FocusId id);
	void focusWindow(FocusId id);
	void focusCurrentOrLast();
	void switchToWindow(FocusId id);
	void foregroundTaken(FocusId id);
	void layerClosed(FocusId layer, FocusId underCursor);

	[[nodiscard]] QList<FocusEffect> takeEffects();

private:
	// The window the pointer can reach: with a special open, not the ones behind it.
	[[nodiscard]] FocusId reachable(FocusId underCursor) const;
	void fullFocus(FocusId id);
	void rawFocus(FocusId id);
	void clear();
	void track(FocusId id);
	void forget(FocusId id);
	void push(FocusEffect::Kind kind, FocusId window = 0, const QString& workspace = {}, FocusId other = 0);

	const FocusWorld& world;
	FocusOptions mOptions;
	FocusId mFocused = 0;
	FocusId mFocusedLayer = 0;
	FocusId mLastMouseFocus = 0;
	double mMouseDelta = 0;
	qint64 mLastMotion = 0;
	QList<FocusId> mHistory;
	QHash<QString, FocusId> mLastFocused;
	QList<FocusEffect> mEffects;
};

} // namespace qs::windows
