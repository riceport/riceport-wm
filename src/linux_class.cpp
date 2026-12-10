#include "linux_class.hpp"

#include <qfileinfo.h>
#include <qhash.h>

namespace qs::windows {

QString linuxClassFor(const QString& exePath, const QString& appId) {
	static const QHash<QString, QString> linuxNames = {
	    {QStringLiteral("spotify"), QStringLiteral("Spotify")},
	    {QStringLiteral("code"), QStringLiteral("Code")},
	    {QStringLiteral("whatsapp.root"), QStringLiteral("whatsapp")},
	    // The shell's own windows, such as a dot's settings.
	    {QStringLiteral("qs"), QStringLiteral("org.quickshell")},
	};
	if (exePath.isEmpty()) return appId;
	const auto name = QFileInfo(exePath).completeBaseName().toLower();
	if (name.isEmpty()) return appId;
	return linuxNames.value(name, name);
}

QStringList linuxClassStandIns(const QString& linuxClass) {
	static const QHash<QString, QStringList> standIns = {
	    {QStringLiteral("windowsterminal"),
	     {QStringLiteral("foot"),
	      QStringLiteral("kitty"),
	      QStringLiteral("ghostty"),
	      QStringLiteral("alacritty"),
	      QStringLiteral("wezterm"),
	      QStringLiteral("konsole"),
	      QStringLiteral("kgx"),
	      QStringLiteral("gnome-terminal"),
	      QStringLiteral("gnome-console"),
	      QStringLiteral("ptyxis"),
	      QStringLiteral("xfce4-terminal"),
	      QStringLiteral("lxterminal"),
	      QStringLiteral("terminator"),
	      QStringLiteral("tilix"),
	      QStringLiteral("st"),
	      QStringLiteral("urxvt"),
	      QStringLiteral("uxterm"),
	      QStringLiteral("xterm")}},
	    // A dot that asks for foot, which is Wayland only, gets kitty with its foot.ini (the foot alias).
	    {QStringLiteral("kitty"), {QStringLiteral("foot")}},
	    {QStringLiteral("discord"), {QStringLiteral("equibop")}},
	};
	return standIns.value(linuxClass);
}

}
