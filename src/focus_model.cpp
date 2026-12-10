#include "focus_model.hpp"

#include <utility>

namespace qs::windows {

namespace {

constexpr qint64 MOTION_WINDOW_MS = 500;

bool special(const QString& workspace) { return workspace.startsWith(QStringLiteral("special")); }

} // namespace

int FocusModel::historyIndex(FocusId id) const {
	const auto index = this->mHistory.lastIndexOf(id);
	return index < 0 ? -1 : static_cast<int>(this->mHistory.size() - 1 - index);
}

FocusId FocusModel::lastFocusedOn(const QString& workspace) const {
	const auto id = this->mLastFocused.value(workspace);
	if (id == 0) return 0;
	const auto facts = this->world.facts(id);
	return facts.exists && facts.mapped && facts.workspace == workspace ? id : 0;
}

FocusId FocusModel::candidateFor(const QString& workspace, FocusId underCursor) const {
	if (auto id = this->lastFocusedOn(workspace)) return id;
	if (underCursor != 0 && this->mOptions.followMouse == 1) {
		const auto facts = this->world.facts(underCursor);
		if (facts.exists && facts.mapped && !facts.layer && facts.workspace == workspace) return underCursor;
	}
	for (auto i = this->mHistory.size() - 1; i >= 0; --i) {
		const auto facts = this->world.facts(this->mHistory[i]);
		if (facts.exists && facts.mapped && !facts.noFocus && facts.workspace == workspace) return this->mHistory[i];
	}
	return 0;
}

void FocusModel::push(FocusEffect::Kind kind, FocusId window, const QString& workspace, FocusId other) {
	this->mEffects.append({.kind = kind, .window = window, .other = other, .workspace = workspace});
}

QList<FocusEffect> FocusModel::takeEffects() { return std::exchange(this->mEffects, {}); }

void FocusModel::track(FocusId id) {
	this->mHistory.removeAll(id);
	this->mHistory.append(id);
}

void FocusModel::forget(FocusId id) {
	this->mHistory.removeAll(id);
	for (auto it = this->mLastFocused.begin(); it != this->mLastFocused.end();) {
		if (it.value() == id) it = this->mLastFocused.erase(it);
		else ++it;
	}
	if (this->mLastMouseFocus == id) this->mLastMouseFocus = 0;
}

void FocusModel::clear() {
	if (this->mFocused == 0 && this->mFocusedLayer == 0) return;
	this->mFocused = 0;
	this->mFocusedLayer = 0;
	this->push(FocusEffect::Kind::Clear);
}

FocusId FocusModel::reachable(FocusId underCursor) const {
	if (underCursor == 0 || this->mOptions.specialFallthrough) return underCursor;
	const auto shown = this->world.activeSpecial();
	if (shown.isEmpty()) return underCursor;
	const auto facts = this->world.facts(underCursor);
	const auto behind = facts.exists && !facts.layer && !facts.pinned && !facts.besideSpecial && facts.workspace != shown;
	return behind ? 0 : underCursor;
}

void FocusModel::rawFocus(FocusId id) {
	if (id != 0 && id == this->mFocused && this->mFocusedLayer == 0) return;
	if (this->world.exclusiveLayerOpen()) return;

	const auto facts = id == 0 ? FocusFacts {} : this->world.facts(id);
	if (!facts.exists || !facts.mapped) {
		this->clear();
		return;
	}
	if (facts.layer) {
		if (facts.layerInput == LayerInput::None || this->mFocusedLayer == id) return;
		this->mFocusedLayer = id;
		this->push(FocusEffect::Kind::FocusLayer, id);
		return;
	}
	if (facts.noFocus) return;

	const auto active = this->world.activeWorkspace();
	const auto shownSpecial = this->world.activeSpecial();
	const auto workspace = facts.pinned ? active : facts.workspace;
	if (!facts.pinned && workspace != active && workspace != shownSpecial) {
		this->mLastFocused.insert(workspace, id);
		this->push(FocusEffect::Kind::SwitchWorkspace, id, workspace);
		return;
	}

	this->mFocusedLayer = 0;
	this->mFocused = id;
	this->mLastFocused.insert(workspace, id);
	if (!shownSpecial.isEmpty() && workspace != shownSpecial && !facts.pinned && !this->mOptions.specialFallthrough) {
		this->push(FocusEffect::Kind::CloseSpecial, 0, shownSpecial);
	}
	this->track(id);
	this->push(FocusEffect::Kind::Focus, id);
}

void FocusModel::fullFocus(FocusId id) {
	const auto facts = id == 0 ? FocusFacts {} : this->world.facts(id);
	if (facts.exists && !facts.floating && !facts.layer) {
		const auto fullscreen = this->world.fullscreenOn(facts.workspace);
		if (fullscreen != 0 && fullscreen != id) {
			switch (this->mOptions.onFocusUnderFullscreen) {
			case 0: id = fullscreen; break;
			case 1: this->push(FocusEffect::Kind::TakeFullscreen, id, {}, fullscreen); break;
			default: this->push(FocusEffect::Kind::ExitFullscreen, fullscreen); break;
			}
		}
	}
	this->rawFocus(id);
}

void FocusModel::mapped(FocusId id, bool silent) {
	if (!this->mHistory.contains(id)) this->mHistory.prepend(id);
	const auto facts = this->world.facts(id);
	if (facts.layer) {
		if (facts.layerInput != LayerInput::None) this->rawFocus(id);
		return;
	}
	if (facts.floating) this->push(FocusEffect::Kind::Raise, id);

	const auto layerHasKeyboard = this->mFocusedLayer != 0
	                           && this->world.facts(this->mFocusedLayer).layerInput != LayerInput::None;
	if (silent || facts.noFocus || facts.noInitialFocus || layerHasKeyboard) return;

	if (!facts.floating) {
		const auto fullscreen = this->world.fullscreenOn(facts.workspace);
		if (fullscreen != 0 && fullscreen != id) {
			switch (this->mOptions.onFocusUnderFullscreen) {
			case 0: return;
			case 1: this->push(FocusEffect::Kind::TakeFullscreen, id, {}, fullscreen); break;
			default: this->push(FocusEffect::Kind::ExitFullscreen, fullscreen); break;
			}
		}
	}
	this->rawFocus(id);
}

void FocusModel::unmapped(FocusId id, FocusId underCursor, FocusId layoutCandidate) {
	if (id != 0 && id == this->mFocusedLayer) {
		this->forget(id);
		this->layerClosed(id, underCursor);
		return;
	}
	const auto wasFocused = id != 0 && id == this->mFocused;
	const auto workspace = this->world.facts(id).workspace;
	this->forget(id);
	if (!wasFocused) return;
	this->mFocused = 0;
	// A special left without windows is about to close: what is behind it can take the focus.
	if (!this->world.workspaceEmpty(this->world.activeSpecial())) underCursor = this->reachable(underCursor);

	auto candidate = this->mOptions.focusOnClose == 1 ? underCursor : layoutCandidate;
	if (candidate == id) candidate = 0;
	if (candidate != 0) {
		const auto facts = this->world.facts(candidate);
		if (!facts.exists || !facts.mapped || facts.layer) candidate = 0;
		else if (special(facts.workspace) && facts.workspace != this->world.activeSpecial()) candidate = 0;
	}
	if (candidate != 0) {
		this->fullFocus(candidate);
		return;
	}
	if (this->world.workspaceEmpty(workspace) || !this->world.activeSpecial().isEmpty()) {
		this->rawFocus(underCursor == id ? 0 : underCursor);
		return;
	}
	this->mFocused = id;
	this->clear();
}

void FocusModel::pointerMoved(const PointerFacts& pointer) {
	if (pointer.buttonsHeld || pointer.dragging) return;
	const auto follow = this->mOptions.followMouse;
	if (follow == 1 && pointer.timeMs - this->mLastMotion < MOTION_WINDOW_MS) this->mMouseDelta += pointer.distance;
	else this->mMouseDelta = 0;
	this->mLastMotion = pointer.timeMs;

	const auto hovered = this->reachable(pointer.hovered);
	if (hovered == 0) return;
	const auto facts = this->world.facts(hovered);
	if (!facts.exists || !facts.mapped) return;
	if (facts.layer) {
		if (facts.layerInput != LayerInput::None && follow != 3) this->rawFocus(hovered);
		return;
	}

	if (follow != 1) {
		if (follow == 3 || hovered == this->mFocused) return;
		const auto focusedFloating = this->mFocused != 0 && this->world.facts(this->mFocused).floating;
		const auto overrideFocus = this->mOptions.floatSwitchOverrideFocus;
		if ((facts.floating && overrideFocus == 2) || (overrideFocus != 0 && focusedFloating != facts.floating)) {
			this->rawFocus(hovered);
		}
		return;
	}

	if (this->mFocused == 0 && this->mFocusedLayer == 0) {
		this->rawFocus(hovered);
		return;
	}
	if (!this->mOptions.mouseRefocus && this->mLastMouseFocus == hovered) return;
	this->mLastMouseFocus = hovered;
	if (this->mMouseDelta > this->mOptions.followMouseThreshold && !facts.noFollowMouse) this->rawFocus(hovered);
}

void FocusModel::clicked(FocusId hovered) {
	if (hovered == 0) return;
	const auto facts = this->world.facts(hovered);
	if (!facts.exists || !facts.mapped) return;
	if (this->mOptions.followMouse != 3) this->rawFocus(hovered);
	if (!facts.layer) this->push(FocusEffect::Kind::Raise, hovered);
}

void FocusModel::workspaceShown(const QString& workspace, FocusId underCursor) {
	if (this->mFocused != 0 && this->mFocusedLayer == 0) {
		const auto facts = this->world.facts(this->mFocused);
		if (facts.exists && facts.mapped && !facts.pinned && facts.workspace == workspace) {
			this->mLastFocused.insert(workspace, this->mFocused);
			return;
		}
	}
	const auto candidate = this->candidateFor(workspace, underCursor);
	if (candidate != 0) this->fullFocus(candidate);
	else this->clear();
}

void FocusModel::specialToggled(bool open, FocusId underCursor) {
	underCursor = this->reachable(underCursor);
	const auto workspace = open ? this->world.activeSpecial() : this->world.activeWorkspace();
	const auto candidate = this->lastFocusedOn(workspace);
	if (candidate != 0) this->fullFocus(candidate);
	else this->rawFocus(underCursor);
}

void FocusModel::activationRequested(FocusId id) {
	if (id == 0 || id == this->mFocused) return;
	const auto facts = this->world.facts(id);
	if (!facts.exists || facts.suppressActivate) return;
	this->push(FocusEffect::Kind::Urgent, id);
	if (!facts.focusOnActivate.value_or(this->mOptions.focusOnActivate) || !facts.mapped) return;
	if (facts.floating) this->push(FocusEffect::Kind::Raise, id);
	this->fullFocus(id);
	this->push(FocusEffect::Kind::WarpCursor, id);
}

void FocusModel::focusWindow(FocusId id) {
	if (id == 0) return;
	this->fullFocus(id);
	this->push(FocusEffect::Kind::WarpCursor, id);
}

void FocusModel::switchToWindow(FocusId id) {
	if (id == 0) return;
	this->fullFocus(id);
	if (!this->mOptions.noWarps) this->push(FocusEffect::Kind::WarpCursor, id);
}

void FocusModel::focusCurrentOrLast() {
	if (this->mHistory.size() <= 1) return;
	this->switchToWindow(this->mHistory[this->mHistory.size() - 2]);
}

void FocusModel::foregroundTaken(FocusId id) {
	if (id == 0 || id == this->mFocused) return;
	this->fullFocus(id);
}

void FocusModel::layerClosed(FocusId layer, FocusId underCursor) {
	if (this->mFocusedLayer != layer) return;
	this->mFocusedLayer = 0;
	underCursor = this->reachable(underCursor);
	if (underCursor != 0 && underCursor != layer) {
		const auto previous = this->mFocused;
		this->mFocused = 0;
		this->rawFocus(underCursor);
		if (this->mFocused == 0 && previous != 0) this->rawFocus(previous);
		return;
	}
	if (this->mFocused != 0) {
		const auto previous = std::exchange(this->mFocused, 0);
		this->rawFocus(previous);
		return;
	}
	this->push(FocusEffect::Kind::Clear);
}

} // namespace qs::windows
