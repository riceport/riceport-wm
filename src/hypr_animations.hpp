#pragma once

#include <array>

#include <qhash.h>
#include <qlist.h>
#include <qpoint.h>
#include <qstring.h>
#include <qstringlist.h>

struct lua_State;

namespace qs::windows {

struct HyprSpring {
	float stiffness = 250.F;
	float damping = 25.F;
	float mass = 1.F;
	float valueEpsilon = 0.001F;
	float velocityEpsilon = 0.001F;
};

class HyprBezier {
public:
	static constexpr int BakedPoints = 255;

	HyprBezier();
	HyprBezier(QPointF p1, QPointF p2);

	[[nodiscard]] float at(float x) const;
	[[nodiscard]] QPointF p1() const { return this->mP1; }
	[[nodiscard]] QPointF p2() const { return this->mP2; }

private:
	QPointF mP1;
	QPointF mP2;
	std::array<QPointF, BakedPoints> baked {};
};

struct HyprAnimation {
	QString source;
	bool enabled = true;
	float speed = 8.F;
	QString curve = QStringLiteral("default");
	QString style;

	[[nodiscard]] bool spring() const { return this->curve.startsWith(QStringLiteral("spring:")); }
	[[nodiscard]] QString springName() const { return this->curve.mid(7); }
	[[nodiscard]] double durationMs() const { return static_cast<double>(this->speed) * 100.0; }
};

struct HyprSpringStep {
	float value = 0.F;
	float velocity = 0.F;
	bool finished = false;
};

class HyprAnimationTree {
public:
	HyprAnimationTree();

	void reset();

	[[nodiscard]] bool hasLeaf(const QString& leaf) const { return this->nodes.contains(leaf); }
	[[nodiscard]] bool hasBezier(const QString& name) const { return this->beziers.contains(name); }
	[[nodiscard]] bool hasSpring(const QString& name) const { return this->springs.contains(name); }

	QString setAnimation(const QString& leaf, bool enabled, float speed, const QString& curve, const QString& style);
	void addBezier(const QString& name, QPointF p1, QPointF p2);
	void addSpring(const QString& name, const HyprSpring& spring);

	[[nodiscard]] HyprAnimation animation(const QString& leaf) const;
	[[nodiscard]] const HyprBezier& bezier(const QString& name) const;
	[[nodiscard]] const HyprSpring& spring(const QString& name) const;
	[[nodiscard]] float progress(const QString& leaf, double elapsedMs) const;
	[[nodiscard]] QStringList leaves() const;

	// Hyprland's animations:enabled: when off, every leaf reads as disabled.
	static void setAllEnabled(bool enabled);
	[[nodiscard]] static bool allEnabled();

	[[nodiscard]] static QString styleError(const QString& leaf, const QString& style);
	[[nodiscard]] static HyprSpringStep advanceSpring(HyprSpringStep step, const HyprSpring& spring, double seconds);

private:
	struct Node {
		QString parent;
		bool overridden = false;
		HyprAnimation values;
	};

	void createNode(const QString& name, const QString& parent = {});
	void setNode(const QString& name, bool enabled, float speed, const QString& curve, const QString& style);

	QHash<QString, Node> nodes;
	QList<QString> order;
	QHash<QString, HyprBezier> beziers;
	QHash<QString, HyprSpring> springs;
};

[[nodiscard]] QString parseHyprCurve(lua_State* L, HyprAnimationTree& tree);
[[nodiscard]] QString parseHyprAnimation(lua_State* L, HyprAnimationTree& tree);

} // namespace qs::windows
