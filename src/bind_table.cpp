#include "bind_table.hpp"

#include "key_names.hpp"

namespace qs::windows {

namespace {

hotkeys::HookTrigger::Kind triggerKind(const hotkeys::KeyCombo& combo, const BindSpec& spec) {
	if (combo.lone == 0) return hotkeys::HookTrigger::Combo;
	return spec.release ? hotkeys::HookTrigger::Tap : hotkeys::HookTrigger::Hold;
}

} // namespace

qsizetype BindTable::load(const QList<BindSpec>& specs, const QString& submap) {
	this->mBinds.clear();
	this->mTriggers.clear();
	qsizetype skipped = 0;

	for (const auto& spec: specs) {
		if (spec.submap != submap && !spec.universal) continue;
		hotkeys::KeyCombo combo;
		QString error;
		if (!hotkeys::parseKeys(spec.keys, combo, error)) {
			skipped++;
			continue;
		}
		const auto index = this->mBinds.size();
		this->mBinds.append(spec);

		const auto kind = triggerKind(combo, spec);
		auto found = false;
		for (auto& trigger: this->mTriggers) {
			if (trigger.kind != kind || trigger.combo != combo) continue;
			trigger.binds.append(index);
			trigger.repeat |= spec.repeat;
			found = true;
			break;
		}
		if (!found) {
			this->mTriggers.append(BindTrigger {.kind = kind, .combo = combo, .binds = {index}, .repeat = spec.repeat});
		}
	}

	return skipped;
}

QList<BindAction> BindTable::fire(qsizetype trigger, BindPhase phase) const {
	QList<BindAction> actions;
	if (trigger < 0 || trigger >= this->mTriggers.size()) return actions;

	for (auto index: this->mTriggers.at(trigger).binds) {
		const auto& bind = this->mBinds.at(index);

		if (!bind.global.isEmpty()) {
			if (phase == BindPhase::Tap || (bind.release && phase == BindPhase::Release)) {
				actions.append({.kind = BindAction::GlobalPress, .global = bind.global});
				actions.append({.kind = BindAction::GlobalRelease, .global = bind.global});
			} else if (!bind.release) {
				if (phase == BindPhase::Press || (phase == BindPhase::Repeat && bind.repeat)) {
					actions.append({.kind = BindAction::GlobalPress, .global = bind.global});
				} else if (phase == BindPhase::Release) {
					actions.append({.kind = BindAction::GlobalRelease, .global = bind.global});
				}
			}
			continue;
		}

		auto run = false;
		if (phase == BindPhase::Tap) run = true;
		else if (bind.release) run = phase == BindPhase::Release;
		else run = phase == BindPhase::Press || (phase == BindPhase::Repeat && bind.repeat);
		if (run) actions.append({.kind = BindAction::Invoke, .function = bind.function});
	}

	return actions;
}

} // namespace qs::windows
