#include <qdir.h>
#include <qelapsedtimer.h>
#include <qfile.h>
#include <qloggingcategory.h>
#include <qtemporarydir.h>
#include <qtest.h>

#include "black_box.hpp"

namespace {

Q_LOGGING_CATEGORY(logKept, "quickshell.windows.tiling", QtWarningMsg);
Q_LOGGING_CATEGORY(logKeys, "quickshell.windows.hotkeys", QtWarningMsg);
Q_LOGGING_CATEGORY(logForeign, "qt.something", QtWarningMsg);

QByteArray readAll(const QString& path) {
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

} // namespace

class BlackBoxTest: public QObject {
	Q_OBJECT;

	QTemporaryDir home;

private slots:
	void initTestCase() {
		QVERIFY(this->home.isValid());
		qputenv("LOCALAPPDATA", this->home.path().toLocal8Bit());
		const auto folder = this->home.path() + QStringLiteral("/Riceport/logs/caja");
		QVERIFY(QDir().mkpath(folder));
		for (auto i = 0; i < 12; ++i) {
			QFile old(folder + QStringLiteral("/caja-2020010%1-000000-000.log").arg(i, 2, 10, QLatin1Char('0')));
			QVERIFY(old.open(QIODevice::WriteOnly));
		}
		QFile other(folder + QStringLiteral("/mio.txt"));
		QVERIFY(other.open(QIODevice::WriteOnly));
		qs::windows::blackbox::start();
	}

	void recordsOurDebugLinesOnly() {
		qCDebug(logKept) << "una ventana se mueve";
		qCInfo(logKept) << "un resumen";
		qCDebug(logKeys) << "una tecla";
		qCDebug(logForeign) << "de otro";
		QDir folder(this->home.path() + QStringLiteral("/Riceport/logs/caja"));
		QByteArray text;
		QTRY_VERIFY((text = readAll(folder.filePath(folder.entryList({QStringLiteral("caja-2*.log")}, QDir::Files, QDir::Name).last()))).contains("una ventana se mueve"));
		QVERIFY(text.contains("tiling: "));
		QVERIFY(text.contains("un resumen"));
		QVERIFY(!text.contains("una tecla"));
		QVERIFY(!text.contains("de otro"));
	}

	void keepsFewFilesAndNobodyElses() {
		QDir folder(this->home.path() + QStringLiteral("/Riceport/logs/caja"));
		QCOMPARE(folder.entryList({QStringLiteral("caja-*.log")}, QDir::Files).size(), 8);
		QVERIFY(folder.exists(QStringLiteral("mio.txt")));
	}

	void filesAFault() {
		qs::windows::blackbox::describeWith([] { return QHash<QString, QByteArray> {{QStringLiteral("clientes.json"), "[]"}}; });
		qCDebug(logKept) << "justo antes del fallo";
		const auto path = qs::windows::blackbox::fileFault(QStringLiteral("prueba ñ"));
		QVERIFY(!path.isEmpty());
		QVERIFY(readAll(path + QStringLiteral("/registro.log")).contains("justo antes del fallo"));
		QVERIFY(readAll(path + QStringLiteral("/LEEME.txt")).contains("prueba ñ"));
		QVERIFY(readAll(path + QStringLiteral("/ventanas.txt")).contains("Progman"));
		QCOMPARE(readAll(path + QStringLiteral("/clientes.json")), QByteArray("[]"));
	}

	void costsLittle() {
		QElapsedTimer timer;
		timer.start();
		for (auto i = 0; i < 20000; ++i) qCDebug(logKept) << "Place" << i << QRect(1, 2, 3, 4);
		qInfo() << "cada aviso cuesta" << static_cast<double>(timer.nsecsElapsed()) / 20000 / 1000 << "us";
		QVERIFY(timer.elapsed() < 2000);
	}
};

QTEST_MAIN(BlackBoxTest)
#include "black_box_test.moc"
