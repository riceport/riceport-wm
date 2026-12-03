#include "hypr_binds.hpp"

#include <qhash.h>
#include <qstring.h>
#include <qstringlist.h>

namespace qs::windows::hypr {

namespace {

int modifierMask(const QString& name) {
	static const QHash<QString, int> masks = {
	    {"shift", 1 << 0}, {"caps", 1 << 1}, {"ctrl", 1 << 2},   {"control", 1 << 2}, {"alt", 1 << 3},
	    {"mod1", 1 << 3},  {"mod2", 1 << 4}, {"mod3", 1 << 5},   {"super", 1 << 6},   {"win", 1 << 6},
	    {"logo", 1 << 6},  {"mod4", 1 << 6}, {"meta", 1 << 6},   {"mod5", 1 << 7},
	};
	return masks.value(name.trimmed().toLower(), 0);
}

struct KeyParts {
	int modmask = 0;
	QString key;
	int keycode = 0;
	bool catchAll = false;
};

KeyParts keyParts(const QString& keys) {
	KeyParts parts;
	auto tokens = keys.split('+');
	for (auto& token: tokens) token = token.trimmed();
	tokens.removeAll(QString());
	if (tokens.isEmpty()) return parts;
	const auto key = tokens.takeLast();
	for (const auto& token: tokens) parts.modmask |= modifierMask(token);
	if (key.startsWith(QStringLiteral("code:"), Qt::CaseInsensitive)) {
		parts.keycode = key.mid(5).toInt();
	} else if (key.compare(QStringLiteral("catchall"), Qt::CaseInsensitive) == 0) {
		parts.catchAll = true;
	} else {
		parts.key = key;
	}
	return parts;
}

QString dispatcherName(const LuaBind& bind) {
	if (bind.dispatcher.isEmpty()) return bind.handler;
	auto name = bind.dispatcher;
	if (name.startsWith(QStringLiteral("hl.dsp."))) name = name.mid(7);
	return name;
}

} // namespace

QJsonObject bindObject(const LuaBind& bind) {
	const auto parts = keyParts(bind.keys);
	return {
	    {"locked", bind.locked},
	    {"mouse", bind.mouse},
	    {"release", bind.release},
	    {"repeat", bind.repeating},
	    {"longPress", bind.longPress},
	    {"non_consuming", bind.nonConsuming},
	    {"has_description", !bind.description.isEmpty()},
	    {"modmask", parts.modmask},
	    {"submap", bind.submap},
	    {"submap_universal", bind.universal},
	    {"key", parts.key},
	    {"keycode", parts.keycode},
	    {"catch_all", parts.catchAll},
	    {"description", bind.description},
	    {"dispatcher", dispatcherName(bind)},
	    {"arg", bind.argument},
	};
}

QJsonArray bindsArray(const QList<LuaBind>& binds) {
	QJsonArray list;
	for (const auto& bind: binds) list.append(bindObject(bind));
	return list;
}

QByteArray bindsText(const QList<LuaBind>& binds) {
	QByteArray text;
	for (const auto& bind: binds) {
		const auto parts = keyParts(bind.keys);
		QByteArray flags;
		if (bind.locked) flags += 'l';
		if (bind.mouse) flags += 'm';
		if (bind.release) flags += 'r';
		if (bind.repeating) flags += 'e';
		if (bind.longPress) flags += 'o';
		if (bind.nonConsuming) flags += 'n';
		if (!bind.description.isEmpty()) flags += 'd';
		text += "bind" + flags + "\n";
		text += "\tmodmask: " + QByteArray::number(parts.modmask) + "\n";
		text += "\tsubmap: " + bind.submap.toUtf8() + "\n";
		text += "\tkey: " + parts.key.toUtf8() + "\n";
		text += "\tkeycode: " + QByteArray::number(parts.keycode) + "\n";
		text += QByteArray("\tcatchall: ") + (parts.catchAll ? "true" : "false") + "\n";
		text += "\tdescription: " + bind.description.toUtf8() + "\n";
		text += "\tdispatcher: " + dispatcherName(bind).toUtf8() + "\n";
		text += "\targ: " + bind.argument.toUtf8() + "\n\n";
	}
	return text;
}

} // namespace qs::windows::hypr
