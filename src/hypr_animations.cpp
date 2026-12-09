#include "hypr_animations.hpp"

#include <algorithm>
#include <cmath>

namespace qs::windows {

namespace {

float cubic(float a, float b, float t) {
	const auto t2 = t * t;
	const auto t3 = t2 * t;
	return (3 * t * (1 - t) * (1 - t) * a) + (3 * t2 * (1 - t) * b) + t3;
}

QString windowStyleError(const QString& style) {
	if (style.startsWith(QStringLiteral("slide")) || style == QStringLiteral("gnome") || style == QStringLiteral("gnomed"))
		return {};
	if (style.startsWith(QStringLiteral("popin"))) return {};
	return QStringLiteral("unknown style");
}

QString workspaceStyleError(const QString& style) {
	if (style.startsWith(QStringLiteral("slide")) || style == QStringLiteral("fade")) return {};
	return QStringLiteral("unknown style");
}

QString layerStyleError(const QString& style) {
	if (style.isEmpty() || style == QStringLiteral("fade") || style.startsWith(QStringLiteral("slide"))
	    || style.startsWith(QStringLiteral("popin")))
		return {};
	return QStringLiteral("unknown style");
}

} // namespace

HyprBezier::HyprBezier(): HyprBezier({0.0, 0.75}, {0.15, 1.0}) {}

HyprBezier::HyprBezier(QPointF p1, QPointF p2): mP1(p1), mP2(p2) {
	const auto x1 = static_cast<float>(p1.x());
	const auto y1 = static_cast<float>(p1.y());
	const auto x2 = static_cast<float>(p2.x());
	const auto y2 = static_cast<float>(p2.y());
	for (int i = 0; i < BakedPoints; ++i) {
		const auto t = static_cast<float>(i + 1) * (1.F / BakedPoints);
		this->baked.at(i) = QPointF(cubic(x1, x2, t), cubic(y1, y2, t));
	}
}

float HyprBezier::at(float x) const {
	if (x >= 1.F) return 1.F;
	if (x <= 0.F) return 0.F;

	int index = 0;
	bool below = true;
	for (int step = (BakedPoints + 1) / 2; step > 0; step /= 2) {
		index += below ? step : -step;
		index = std::clamp(index, 0, BakedPoints - 1);
		below = static_cast<float>(this->baked.at(index).x()) < x;
	}

	const auto lower = std::clamp(index - static_cast<int>(!below || index == BakedPoints - 1), 0, BakedPoints - 2);
	const auto low = this->baked.at(lower);
	const auto high = this->baked.at(lower + 1);
	const auto dx = static_cast<float>(high.x() - low.x());
	if (dx <= 1e-6F) return static_cast<float>(low.y());

	const auto part = (x - static_cast<float>(low.x())) / dx;
	if (std::isnan(part) || std::isinf(part)) return static_cast<float>(low.y());
	return static_cast<float>(low.y()) + (static_cast<float>(high.y() - low.y()) * part);
}

HyprAnimationTree::HyprAnimationTree() { this->reset(); }

void HyprAnimationTree::reset() {
	this->nodes.clear();
	this->order.clear();
	this->beziers.clear();
	this->springs.clear();
	this->beziers.insert(QStringLiteral("default"), HyprBezier());
	this->beziers.insert(QStringLiteral("linear"), HyprBezier({0.0, 0.0}, {1.0, 1.0}));
	this->springs.insert(QStringLiteral("default"), HyprSpring());

	this->createNode(QStringLiteral("__internal_fadeCTM"));
	this->createNode(QStringLiteral("global"));

	for (const auto* name: {"windows", "layers", "fade", "border", "borderangle", "shadowangle", "glowangle", "workspaces",
	                        "zoomFactor", "monitorAdded"})
		this->createNode(QString::fromLatin1(name), QStringLiteral("global"));

	this->createNode(QStringLiteral("layersIn"), QStringLiteral("layers"));
	this->createNode(QStringLiteral("layersOut"), QStringLiteral("layers"));

	this->createNode(QStringLiteral("windowsIn"), QStringLiteral("windows"));
	this->createNode(QStringLiteral("windowsOut"), QStringLiteral("windows"));
	this->createNode(QStringLiteral("windowsMove"), QStringLiteral("windows"));

	for (const auto* name: {"fadeIn", "fadeOut", "fadeSwitch", "fadeShadow", "fadeGlow", "fadeDim", "fadeLayers"})
		this->createNode(QString::fromLatin1(name), QStringLiteral("fade"));
	this->createNode(QStringLiteral("fadeLayersIn"), QStringLiteral("fadeLayers"));
	this->createNode(QStringLiteral("fadeLayersOut"), QStringLiteral("fadeLayers"));
	this->createNode(QStringLiteral("fadePopups"), QStringLiteral("fade"));
	this->createNode(QStringLiteral("fadePopupsIn"), QStringLiteral("fadePopups"));
	this->createNode(QStringLiteral("fadePopupsOut"), QStringLiteral("fadePopups"));
	this->createNode(QStringLiteral("fadeDpms"), QStringLiteral("fade"));

	this->createNode(QStringLiteral("workspacesIn"), QStringLiteral("workspaces"));
	this->createNode(QStringLiteral("workspacesOut"), QStringLiteral("workspaces"));
	this->createNode(QStringLiteral("specialWorkspace"), QStringLiteral("workspaces"));
	this->createNode(QStringLiteral("specialWorkspaceIn"), QStringLiteral("specialWorkspace"));
	this->createNode(QStringLiteral("specialWorkspaceOut"), QStringLiteral("specialWorkspace"));

	this->setNode(QStringLiteral("global"), true, 8.F, QStringLiteral("default"), {});
	this->setNode(QStringLiteral("__internal_fadeCTM"), true, 5.F, QStringLiteral("linear"), {});
	this->setNode(QStringLiteral("borderangle"), false, 1.F, QStringLiteral("default"), {});
	this->setNode(QStringLiteral("shadowangle"), false, 1.F, QStringLiteral("default"), {});
	this->setNode(QStringLiteral("glowangle"), false, 1.F, QStringLiteral("default"), {});
}

void HyprAnimationTree::createNode(const QString& name, const QString& parent) {
	Node node;
	node.parent = this->nodes.contains(parent) ? parent : QString();
	node.values = node.parent.isEmpty() ? HyprAnimation {.source = name} : this->nodes.value(node.parent).values;
	this->nodes.insert(name, node);
	this->order.append(name);
}

void HyprAnimationTree::setNode(const QString& name, bool enabled, float speed, const QString& curve, const QString& style) {
	auto it = this->nodes.find(name);
	if (it == this->nodes.end()) return;
	it->overridden = true;
	it->values = {.source = name, .enabled = enabled, .speed = speed, .curve = curve, .style = style};

	QList<QString> parents {name};
	while (!parents.isEmpty()) {
		const auto parent = parents.takeFirst();
		const auto values = this->nodes.value(parent).values;
		for (const auto& child: this->order) {
			auto& node = this->nodes[child];
			if (node.parent != parent || node.overridden) continue;
			node.values = values;
			parents.append(child);
		}
	}
}

QString HyprAnimationTree::setAnimation(
    const QString& leaf,
    bool enabled,
    float speed,
    const QString& curve,
    const QString& style
) {
	if (!this->hasLeaf(leaf)) return QStringLiteral("no such animation leaf \"%1\"").arg(leaf);
	if (!enabled) {
		this->setNode(leaf, false, 1.F, QStringLiteral("default"), {});
		return {};
	}
	if (speed <= 0.F) return QStringLiteral("speed must be greater than 0");
	if (curve.startsWith(QStringLiteral("spring:"))) {
		if (!this->hasSpring(curve.mid(7))) return QStringLiteral("no such spring \"%1\"").arg(curve.mid(7));
	} else if (!this->hasBezier(curve)) {
		return QStringLiteral("no such bezier \"%1\"").arg(curve);
	}
	if (!style.isEmpty()) {
		const auto error = styleError(leaf, style);
		if (!error.isEmpty()) return error;
	}
	this->setNode(leaf, true, speed, curve, style);
	return {};
}

void HyprAnimationTree::addBezier(const QString& name, QPointF p1, QPointF p2) { this->beziers.insert(name, HyprBezier(p1, p2)); }

void HyprAnimationTree::addSpring(const QString& name, const HyprSpring& spring) { this->springs.insert(name, spring); }

namespace {
bool gAllEnabled = true; // NOLINT
}

void HyprAnimationTree::setAllEnabled(bool enabled) { gAllEnabled = enabled; }

bool HyprAnimationTree::allEnabled() { return gAllEnabled; }

HyprAnimation HyprAnimationTree::animation(const QString& leaf) const {
	auto values = this->nodes.contains(leaf) ? this->nodes.value(leaf).values : this->nodes.value(QStringLiteral("global")).values;
	if (!gAllEnabled) values.enabled = false;
	return values;
}

const HyprBezier& HyprAnimationTree::bezier(const QString& name) const {
	const auto it = this->beziers.constFind(name);
	return it == this->beziers.constEnd() ? *this->beziers.constFind(QStringLiteral("default")) : *it;
}

const HyprSpring& HyprAnimationTree::spring(const QString& name) const {
	const auto it = this->springs.constFind(name);
	return it == this->springs.constEnd() ? *this->springs.constFind(QStringLiteral("default")) : *it;
}

float HyprAnimationTree::progress(const QString& leaf, double elapsedMs) const {
	const auto anim = this->animation(leaf);
	if (!anim.enabled || anim.speed <= 0.F) return 1.F;
	const auto spent = std::clamp(static_cast<float>((elapsedMs / 100.0) / anim.speed), 0.F, 1.F);
	if (spent >= 1.F) return 1.F;
	return this->bezier(anim.curve).at(spent);
}

QStringList HyprAnimationTree::leaves() const { return this->order; }

QString HyprAnimationTree::styleError(const QString& leaf, const QString& style) {
	if (leaf.startsWith(QStringLiteral("window"))) return windowStyleError(style);
	if (leaf.startsWith(QStringLiteral("workspaces")) || leaf.startsWith(QStringLiteral("specialWorkspace")))
		return workspaceStyleError(style);
	if (leaf.endsWith(QStringLiteral("angle")))
		return style == QStringLiteral("loop") || style == QStringLiteral("once") ? QString() : QStringLiteral("unknown style");
	if (leaf.startsWith(QStringLiteral("layers"))) return layerStyleError(style);
	return QStringLiteral("animation has no styles");
}

HyprSpringStep HyprAnimationTree::advanceSpring(HyprSpringStep step, const HyprSpring& spring, double seconds) {
	const auto dt = std::max(static_cast<float>(seconds), 0.F);
	if (dt <= 0.F) return step;

	const auto mass = std::max(spring.mass, 0.0001F);
	const auto stiffness = std::max(spring.stiffness, 0.0001F);
	const auto damping = std::max(spring.damping, 0.F);
	const auto displacement = step.value - 1.F;
	const auto omega0 = std::sqrt(stiffness / mass);
	const auto gamma = damping / (2.F * mass);
	auto velocity = step.velocity;

	if (gamma < omega0) {
		const auto omegaD = std::sqrt((omega0 * omega0) - (gamma * gamma));
		const auto e = std::exp(-gamma * dt);
		const auto s = std::sin(omegaD * dt);
		const auto c = std::cos(omegaD * dt);
		step.value = 1.F + (e * ((displacement * c) + (((velocity + (gamma * displacement)) / omegaD) * s)));
		step.velocity = e * ((velocity * c) - ((((gamma * velocity) + (omega0 * omega0 * displacement)) / omegaD) * s));
	} else if (std::abs(gamma - omega0) <= std::max(omega0, 1.F) * 0.0001F) {
		const auto e = std::exp(-gamma * dt);
		const auto b = velocity + (gamma * displacement);
		step.value = 1.F + (e * (displacement + (b * dt)));
		step.velocity = e * (velocity - (gamma * b * dt));
	} else {
		const auto root = std::sqrt((gamma * gamma) - (omega0 * omega0));
		const auto r1 = -gamma + root;
		const auto r2 = -gamma - root;
		const auto a = (velocity - (r2 * displacement)) / (r1 - r2);
		const auto b = displacement - a;
		const auto e1 = std::exp(r1 * dt);
		const auto e2 = std::exp(r2 * dt);
		step.value = 1.F + (a * e1) + (b * e2);
		step.velocity = (a * r1 * e1) + (b * r2 * e2);
	}

	step.finished = std::abs(1.F - step.value) <= spring.valueEpsilon && std::abs(step.velocity) <= spring.velocityEpsilon;
	if (step.finished) {
		step.value = 1.F;
		step.velocity = 0.F;
	}
	return step;
}

} // namespace qs::windows
