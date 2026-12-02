#pragma once

#include <functional>

#include <qbytearray.h>
#include <qcbormap.h>
#include <qlist.h>
#include <qobject.h>
#include <qpointer.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtmetamacros.h>

class QLocalServer;
class QLocalSocket;
class QTimer;

namespace riceport::state {

QString pipeName();
bool outOfProcess();

class FrameReader {
public:
	static QByteArray encode(const QCborMap& envelope);
	void append(const QByteArray& data);
	bool next(QCborMap& envelope);
	void clear();

private:
	QByteArray buffer;
};

class Server: public QObject {
	Q_OBJECT;

public:
	using Handler = std::function<void(const QCborMap&)>;
	using Query = std::function<QByteArray(const QCborMap&)>;

	explicit Server(Handler handler, Query query, QObject* parent = nullptr);
	~Server() override;
	Q_DISABLE_COPY_MOVE(Server);

	bool listen(const QString& name);
	void send(const QCborMap& message);
	[[nodiscard]] bool hasClient() const;
	[[nodiscard]] quint32 clientProcessId() const;

signals:
	void clientConnected();
	void clientDisconnected();

private:
	void accept();
	void read();

	Handler handler;
	Query query;
	QLocalServer* server;
	QPointer<QLocalSocket> client;
	FrameReader reader;
};

class Client: public QObject {
	Q_OBJECT;

public:
	using Sink = std::function<void(const QCborMap&)>;

	explicit Client(QString name, Sink sink, QObject* parent = nullptr);
	Q_DISABLE_COPY_MOVE(Client);

	void send(const QCborMap& message);
	[[nodiscard]] QByteArray query(const QCborMap& request, int timeoutMs = 2000);
	[[nodiscard]] bool isConnected() const;

signals:
	void connected();
	void disconnected();

private:
	void connectNow();
	void read();
	void deliver(const QCborMap& envelope);
	void deliverHeld();
	bool write(const QCborMap& envelope);

	QString name;
	Sink sink;
	QLocalSocket* socket;
	QTimer* retry;
	FrameReader reader;
	QList<QCborMap> outbox;
	QList<QCborMap> held;
	qint64 nextQuery = 1;
	bool waiting = false;
};

} // namespace riceport::state
