#include <qobject.h>
#include <qtest.h>
#include <qtestcase.h>

#include "hypr_window_rules.hpp"
#include "hypr_workspace_rules.hpp"
#include "linux_class.hpp"

using qs::windows::evaluateWindowRules;
using qs::windows::HyprWindowFacts;
using qs::windows::HyprWindowRule;
using qs::windows::evaluateWorkspaceRules;
using qs::windows::firstGap;
using qs::windows::HyprWorkspaceFacts;
using qs::windows::HyprWorkspaceRule;
using qs::windows::linuxClassFor;
using qs::windows::linuxClassStandIns;
using qs::windows::parseOpacityRule;
using qs::windows::workspaceSelectorMatches;

namespace {

HyprWindowRule tagRule(const QString& field, const QString& pattern, const QString& tag) {
	return {.match = {{field, pattern}}, .effects = {{QStringLiteral("tag"), '+' + tag}}};
}

HyprWindowRule tagEffect(const QString& tag, const QString& key, const QString& value) {
	return {.match = {{QStringLiteral("tag"), tag}}, .effects = {{key, value}}};
}

QList<HyprWindowRule> specialRules() {
	return {
	    tagRule(QStringLiteral("class"), QStringLiteral("discord|equibop|vesktop"), QStringLiteral("communication_app")),
	    tagRule(QStringLiteral("class"), QStringLiteral("Spotify"), QStringLiteral("music_player")),
	    tagRule(QStringLiteral("initial_title"), QStringLiteral("Spotify|Spotify Free"), QStringLiteral("music_player")),
	    tagEffect(QStringLiteral("music_player"), QStringLiteral("workspace"), QStringLiteral("special:music")),
	    tagEffect(QStringLiteral("communication_app"), QStringLiteral("workspace"), QStringLiteral("special:communication")),
	};
}

}

class HyprWindowRulesTest: public QObject {
	Q_OBJECT;

private slots:
	static void opacityRuleLikeHyprland() {
		const auto caelestia = parseOpacityRule(QStringLiteral("0.95 override"));
		QVERIFY(caelestia.has_value());
		QCOMPARE(caelestia->inactive.applied(0.9F), 0.95F);
		QVERIFY(caelestia->fullscreen.overridden);
		const auto plain = parseOpacityRule(QStringLiteral("0.8 0.5"));
		QVERIFY(plain.has_value());
		QCOMPARE(plain->active.applied(0.5F), 0.4F);
		QCOMPARE(plain->inactive.applied(1.F), 0.5F);
		QCOMPARE(plain->fullscreen.alpha, 1.F);
		const auto second = parseOpacityRule(QStringLiteral("1.0 override 0.7 override"));
		QVERIFY(second->active.overridden && second->inactive.overridden);
		QVERIFY(!parseOpacityRule(QString()).has_value());
		QVERIFY(!parseOpacityRule(QStringLiteral("0.1 0.2 0.3 0.4")).has_value());
	}

	static void tagsCarryEffects() {
		const auto result = evaluateWindowRules(specialRules(), {.className = QStringLiteral("discord")});
		QVERIFY(result.tags.contains(QStringLiteral("communication_app")));
		QCOMPARE(result.effects.value(QStringLiteral("workspace")), QStringLiteral("special:communication"));
	}

	static void classIsMatchedWhole() {
		const auto result = evaluateWindowRules(specialRules(), {.className = QStringLiteral("discordcanary")});
		QVERIFY(result.tags.isEmpty());
		QVERIFY(!result.effects.contains(QStringLiteral("workspace")));
	}

	static void initialTitleMatches() {
		const auto result = evaluateWindowRules(specialRules(), {.className = QStringLiteral("x"), .initialTitle = QStringLiteral("Spotify Free")});
		QCOMPARE(result.effects.value(QStringLiteral("workspace")), QStringLiteral("special:music"));
	}

	static void negativeAndBooleans() {
		const QList<HyprWindowRule> rules {
		    {.match = {{QStringLiteral("fullscreen"), QStringLiteral("false")}}, .effects = {{QStringLiteral("opacity"), QStringLiteral("0.9")}}},
		    {.match = {{QStringLiteral("class"), QStringLiteral("negative:kitty")}}, .effects = {{QStringLiteral("center"), QStringLiteral("true")}}},
		    {.match = {{QStringLiteral("unknown_field"), QStringLiteral("x")}}, .effects = {{QStringLiteral("pin"), QStringLiteral("true")}}},
		};
		const auto result = evaluateWindowRules(rules, {.className = QStringLiteral("foot")});
		QCOMPARE(result.effects.value(QStringLiteral("opacity")), QStringLiteral("0.9"));
		QCOMPARE(result.effects.value(QStringLiteral("center")), QStringLiteral("true"));
		QVERIFY(!result.effects.contains(QStringLiteral("pin")));
	}

	static void workspaceSelectors() {
		const HyprWorkspaceFacts single {.id = 1, .name = QStringLiteral("1"), .tiled = 1};
		const HyprWorkspaceFacts two {.id = 1, .name = QStringLiteral("1"), .tiled = 2};
		const HyprWorkspaceFacts special {.id = -98, .name = QStringLiteral("special:special"), .special = true, .tiled = 1};
		const HyprWorkspaceFacts maximized {.id = 2, .name = QStringLiteral("2"), .tiled = 1, .fullscreenState = 1};
		QVERIFY(workspaceSelectorMatches(QStringLiteral("w[tv1]s[false]"), single));
		QVERIFY(!workspaceSelectorMatches(QStringLiteral("w[tv1]s[false]"), two));
		QVERIFY(!workspaceSelectorMatches(QStringLiteral("w[tv1]s[false]"), special));
		QVERIFY(workspaceSelectorMatches(QStringLiteral("special:special"), special));
		QVERIFY(workspaceSelectorMatches(QStringLiteral("special"), special));
		QVERIFY(!workspaceSelectorMatches(QStringLiteral("special:music"), special));
		QVERIFY(workspaceSelectorMatches(QStringLiteral("f[1]s[false]"), maximized));
		QVERIFY(workspaceSelectorMatches(QStringLiteral("r[1-3]"), maximized));
		QVERIFY(workspaceSelectorMatches(QStringLiteral("1"), single));
		QVERIFY(!workspaceSelectorMatches(QStringLiteral("w[t1"), single));
	}

	static void workspaceRulesMerge() {
		const QList<HyprWorkspaceRule> rules {
		    {.selector = QStringLiteral("w[tv1]s[false]"), .effects = {{QStringLiteral("gaps_out"), QStringLiteral("20")}}},
		    {.selector = QStringLiteral("1"), .effects = {{QStringLiteral("gaps_out"), QStringLiteral("40")}, {QStringLiteral("gaps_in"), QStringLiteral("3")}}},
		};
		const auto effects = evaluateWorkspaceRules(rules, {.id = 1, .name = QStringLiteral("1"), .tiled = 1});
		QCOMPARE(effects.value(QStringLiteral("gaps_out")), QStringLiteral("40"));
		QCOMPARE(effects.value(QStringLiteral("gaps_in")), QStringLiteral("3"));
		QCOMPARE(firstGap(QStringLiteral("20 10 20 10"), 5), 20);
		QCOMPARE(firstGap(QString(), 5), 5);
	}

	static void linuxClassNames() {
		QCOMPARE(linuxClassFor(QStringLiteral("C:/Users/a/AppData/Local/Discord/app-1.0/Discord.exe"), QStringLiteral("com.squirrel.Discord.Discord")), QStringLiteral("discord"));
		QCOMPARE(linuxClassFor(QStringLiteral("C:/x/Spotify.exe"), QStringLiteral("Spotify")), QStringLiteral("Spotify"));
		QCOMPARE(linuxClassFor(QStringLiteral("C:/x/WhatsApp.Root.exe"), QStringLiteral("5319275A.WhatsAppDesktop!App")), QStringLiteral("whatsapp"));
		QCOMPARE(linuxClassFor(QString(), QStringLiteral("some.app")), QStringLiteral("some.app"));
		QCOMPARE(linuxClassFor(QStringLiteral("C:/x/app/qs.EXE"), QStringLiteral("qs")), QStringLiteral("org.quickshell"));
	}
	static void standInsMatchTheDotsClasses() {
		const QList<HyprWindowRule> rules {
		    tagRule(QStringLiteral("class"), QStringLiteral("foot"), QStringLiteral("opaque")),
		    tagRule(QStringLiteral("class"), QStringLiteral("equibop"), QStringLiteral("opaque")),
		    tagRule(QStringLiteral("initial_class"), QStringLiteral("kitty"), QStringLiteral("term")),
		    tagRule(QStringLiteral("class"), QStringLiteral("negative:foot"), QStringLiteral("notfoot")),
		    tagEffect(QStringLiteral("opaque"), QStringLiteral("opaque"), QStringLiteral("true")),
		};
		const auto terminal = evaluateWindowRules(rules, {
		    .className = QStringLiteral("windowsterminal"),
		    .classStandIns = linuxClassStandIns(QStringLiteral("windowsterminal")),
		    .initialClass = QStringLiteral("windowsterminal"),
		    .initialClassStandIns = linuxClassStandIns(QStringLiteral("windowsterminal")),
		});
		QVERIFY(terminal.tags.contains(QStringLiteral("opaque")));
		QVERIFY(qs::windows::hyprRuleEnabled(terminal.effects.value(QStringLiteral("opaque"))));
		QVERIFY(terminal.tags.contains(QStringLiteral("term")));
		QVERIFY(!terminal.tags.contains(QStringLiteral("notfoot")));

		const auto discord = evaluateWindowRules(rules, {
		    .className = QStringLiteral("discord"),
		    .classStandIns = linuxClassStandIns(QStringLiteral("discord")),
		});
		// Another client's rules are not its own: dots name discord as such.
		QVERIFY(!discord.tags.contains(QStringLiteral("opaque")));

		const auto vesktop = evaluateWindowRules(rules, {
		    .className = QStringLiteral("vesktop"),
		    .classStandIns = linuxClassStandIns(QStringLiteral("vesktop")),
		});
		QVERIFY(!vesktop.tags.contains(QStringLiteral("opaque")));
		QVERIFY(!qs::windows::hyprRuleEnabled(vesktop.effects.value(QStringLiteral("opaque"))));
		QVERIFY(vesktop.tags.contains(QStringLiteral("notfoot")));
	}

	void aPatternGivesTheSameAnswerEveryTime() {
		const QList<HyprWindowRule> rules {
		    tagRule(QStringLiteral("class"), QStringLiteral("^(steam)$"), QStringLiteral("is")),
		    tagRule(QStringLiteral("class"), QStringLiteral("negative:^(steam)$"), QStringLiteral("not")),
		    tagRule(QStringLiteral("title"), QStringLiteral("(unclosed"), QStringLiteral("broken")),
		};
		for (auto i = 0; i < 3; ++i) {
			const auto steam = evaluateWindowRules(rules, {.className = QStringLiteral("steam"), .title = QStringLiteral("(unclosed")});
			QCOMPARE(steam.tags, QSet<QString> {QStringLiteral("is")});
			const auto other = evaluateWindowRules(rules, {.className = QStringLiteral("zen"), .title = QStringLiteral("x")});
			QCOMPARE(other.tags, QSet<QString> {QStringLiteral("not")});
		}
	}

	// As many rules as end-4 writes: every question about a window goes through all of them.
	void askingManyRules() {
		QList<HyprWindowRule> rules;
		for (auto i = 0; i < 120; ++i)
			rules.append(tagRule(i % 2 == 0 ? QStringLiteral("class") : QStringLiteral("title"),
			                     QStringLiteral("^(.*program%1.*|other%1)$").arg(i), QStringLiteral("t")));
		const HyprWindowFacts facts {.className = QStringLiteral("windowsterminal"), .title = QStringLiteral("a window title")};
		QBENCHMARK { (void)evaluateWindowRules(rules, facts); }
	}
};

QTEST_APPLESS_MAIN(HyprWindowRulesTest);
#include "hypr_window_rules_test.moc"
