#include "state_channel.hpp"

#include <utility>

#include <qcborvalue.h>
#include <qdeadlinetimer.h>
#include <qlocalserver.h>
#include <qlocalsocket.h>
#include <qtimer.h>
#include <qtypes.h>
#include <windows.h>

#include "pipes.hpp"

namespace riceport::state {

namespace {

constexpr qsizetype MAX_FRAME = 64 * 1024 * 1024;
constexpr qsizetype MAX_OUTBOX = 8192;
constexpr int RETRY_MS = 250;
constexpr qint64 SENT_MESSAGE_SLICE_MS = 5;

enum Kind : qint64 {
	Message = 0,
	Request = 1,
	Reply = 2,
};

QCborMap envelope(Kind kind, qint64 id, const QCborMap& body) {
	QCborMap result {{QStringLiteral("k"), kind}, {QStringLiteral("m"), body}};
	if (id != 0) result.insert(QStringLiteral("id"), id);
	return result;
}

Kind kindOf(const QCborMap& envelope) { return static_cast<Kind>(envelope.value(QStringLiteral("k")).toInteger()); }
qint64 idOf(const QCborMap& envelope) { return envelope.value(QStringLiteral("id")).toInteger(); }
QCborMap bodyOf(const QCborMap& envelope) { return envelope.value(QStringLiteral("m")).toMap(); }

} // namespace

QString pipeName() { return QString::fromStdWString(riceport::wm::pipeBase() + L".state"); }

QByteArray FrameReader::encode(const QCborMap& envelope) {
	const auto payload = envelope.toCborValue().toCbor();
	const auto size = static_cast<quint32>(payload.size());
	QByteArray frame;
	frame.reserve(payload.size() + 4);
	for (int shift = 0; shift < 32; shift += 8) frame.append(static_cast<char>((size >> shift) & 0xff));
	frame.append(payload);
	return frame;
}

void FrameReader::append(const QByteArray& data) { this->buffer.append(data); }

void FrameReader::clear() { this->buffer.clear(); }

bool FrameReader::next(QCborMap& envelope) {
	for (;;) {
		if (this->buffer.size() < 4) return false;
		quint32 size = 0;
		for (int i = 0; i < 4; ++i) size |= static_cast<quint32>(static_cast<quint8>(this->buffer.at(i))) << (i * 8);
		if (size > MAX_FRAME) {
			this->buffer.clear();
			return false;
		}
		if (this->buffer.size() < 4 + static_cast<qsizetype>(size)) return false;
		const auto value = QCborValue::fromCbor(this->buffer.mid(4, size));
		this->buffer.remove(0, 4 + size);
		if (!value.isMap()) continue;
		envelope = value.toMap();
		return true;
	}
}

Server::Server(Handler handler, Query query, QObject* parent)
    : QObject(parent)
    , handler(std::move(handler))
    , query(std::move(query))
    , server(new QLocalServer(this)) {
	this->server->setSocketOptions(QLocalServer::UserAccessOption);
	QObject::connect(this->server, &QLocalServer::newConnection, this, &Server::accept);
}

Server::~Server() {
	if (this->client) this->client->abort();
}

bool Server::listen(const QString& name) {
	QLocalServer::removeServer(name);
	return this->server->listen(name);
}

quint32 Server::clientProcessId() const {
	if (!this->client) return 0;
	ULONG pid = 0;
	auto* pipe = reinterpret_cast<HANDLE>(this->client->socketDescriptor()); // NOLINT
	return GetNamedPipeClientProcessId(pipe, &pid) ? static_cast<quint32>(pid) : 0;
}

bool Server::hasClient() const { return this->client && this->client->state() == QLocalSocket::ConnectedState; }

void Server::accept() {
	while (auto* socket = this->server->nextPendingConnection()) {
		if (this->client) {
			QObject::disconnect(this->client, nullptr, this, nullptr);
			this->client->abort();
			this->client->deleteLater();
		}
		this->client = socket;
		this->reader.clear();
		QObject::connect(socket, &QLocalSocket::readyRead, this, &Server::read);
		QObject::connect(socket, &QLocalSocket::disconnected, this, [this, socket]() {
			socket->deleteLater();
			if (this->client != socket) return;
			this->client = nullptr;
			emit this->clientDisconnected();
		});
		emit this->clientConnected();
		this->read();
	}
}

void Server::read() {
	if (!this->client) return;
	this->reader.append(this->client->readAll());
	QCborMap incoming;
	while (this->reader.next(incoming)) {
		const auto kind = kindOf(incoming);
		if (kind == Message) {
			if (this->handler) this->handler(bodyOf(incoming));
		} else if (kind == Request) {
			const auto answer = this->query ? this->query(bodyOf(incoming)) : QByteArray("unknown request");
			if (!this->client) return;
			QCborMap reply {{QStringLiteral("k"), Reply}, {QStringLiteral("id"), idOf(incoming)}, {QStringLiteral("b"), answer}};
			this->client->write(FrameReader::encode(reply));
		}
		if (!this->client) return;
	}
}

void Server::send(const QCborMap& message) {
	if (!this->hasClient()) return;
	this->client->write(FrameReader::encode(envelope(Message, 0, message)));
}

Client::Client(QString name, Sink sink, QObject* parent)
    : QObject(parent)
    , name(std::move(name))
    , sink(std::move(sink))
    , socket(new QLocalSocket(this))
    , retry(new QTimer(this)) {
	this->retry->setSingleShot(true);
	this->retry->setInterval(RETRY_MS);
	QObject::connect(this->retry, &QTimer::timeout, this, &Client::connectNow);
	QObject::connect(this->socket, &QLocalSocket::readyRead, this, &Client::read);
	QObject::connect(this->socket, &QLocalSocket::connected, this, [this]() {
		this->reader.clear();
		auto pending = std::exchange(this->outbox, {});
		for (const auto& message: pending) this->write(envelope(Message, 0, message));
		emit this->connected();
	});
	QObject::connect(this->socket, &QLocalSocket::disconnected, this, [this]() {
		emit this->disconnected();
		this->retry->start();
	});
	QObject::connect(this->socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
		if (this->socket->state() == QLocalSocket::UnconnectedState) this->retry->start();
	});
	this->connectNow();
}

bool Client::isConnected() const { return this->socket->state() == QLocalSocket::ConnectedState; }

void Client::connectNow() {
	if (this->socket->state() != QLocalSocket::UnconnectedState) return;
	this->socket->connectToServer(this->name);
}

bool Client::write(const QCborMap& envelope) {
	if (!this->isConnected()) return false;
	return this->socket->write(FrameReader::encode(envelope)) >= 0;
}

void Client::send(const QCborMap& message) {
	if (this->write(envelope(Message, 0, message))) return;
	if (this->outbox.size() >= MAX_OUTBOX) this->outbox.removeFirst();
	this->outbox.append(message);
}

QByteArray Client::query(const QCborMap& request, int timeoutMs) {
	if (!this->isConnected()) return QByteArrayLiteral("window manager not connected");
	const auto id = this->nextQuery++;
	if (!this->write(envelope(Request, id, request))) return QByteArrayLiteral("window manager not connected");
	this->socket->flush();

	const QDeadlineTimer deadline(timeoutMs);
	this->waiting = true;
	const auto finish = [this](QByteArray answer) {
		this->waiting = false;
		if (!this->held.isEmpty()) QTimer::singleShot(0, this, &Client::deliverHeld);
		return answer;
	};
	for (;;) {
		QCborMap incoming;
		while (this->reader.next(incoming)) {
			if (kindOf(incoming) == Reply && idOf(incoming) == id) return finish(incoming.value(QStringLiteral("b")).toByteArray());
			this->held.append(incoming);
		}
		if (deadline.hasExpired() || !this->isConnected()) break;
		if (this->socket->bytesAvailable() == 0) {
			MSG sent;
			PeekMessageW(&sent, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
			const auto slice = qMin<qint64>(SENT_MESSAGE_SLICE_MS, qMax<qint64>(1, deadline.remainingTime()));
			this->socket->waitForReadyRead(static_cast<int>(slice));
		}
		this->reader.append(this->socket->readAll());
	}
	return finish(QByteArrayLiteral("window manager did not answer"));
}

void Client::deliverHeld() {
	auto pending = std::exchange(this->held, {});
	for (const auto& envelope: pending) this->deliver(envelope);
}

void Client::deliver(const QCborMap& envelope) {
	if (kindOf(envelope) == Message && this->sink) this->sink(bodyOf(envelope));
}

void Client::read() {
	if (this->waiting) return;
	this->deliverHeld();
	this->reader.append(this->socket->readAll());
	QCborMap incoming;
	while (this->reader.next(incoming)) this->deliver(incoming);
}

} // namespace riceport::state
