#include "hub.hpp"

#include <chrono>
#include <thread>

#include "pipes.hpp"

namespace riceport::wm {

namespace {

constexpr size_t MAX_QUEUED_EVENTS = 4096;
constexpr auto PROVIDER_TIMEOUT = std::chrono::seconds(2);

std::string escapeLine(const std::string& text) {
	std::string out;
	out.reserve(text.size());
	for (auto c: text) {
		if (c == '\\') out += "\\\\";
		else if (c == '\n') out += "\\n";
		else if (c == '\r') out += "\\r";
		else out += c;
	}
	return out;
}

std::string unescapeLine(const std::string& text) {
	std::string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] != '\\' || i + 1 == text.size()) {
			out += text[i];
			continue;
		}
		auto next = text[++i];
		out += next == 'n' ? '\n' : next == 'r' ? '\r' : next;
	}
	return out;
}

HANDLE acceptOne(const std::wstring& name, DWORD openMode) {
	auto* pipe = createServerPipe(name, openMode);
	if (pipe == INVALID_HANDLE_VALUE) return pipe;
	if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
		CloseHandle(pipe);
		return INVALID_HANDLE_VALUE;
	}
	return pipe;
}

} // namespace

bool Hub::start() {
	auto* probe = createServerPipe(requestPipe(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE);
	if (probe == INVALID_HANDLE_VALUE) return false;
	CloseHandle(probe);
	std::thread([this] { this->acceptRequests(requestPipe()); }).detach();
	std::thread([this] { this->acceptEvents(eventPipe()); }).detach();
	std::thread([this] { this->acceptProvider(); }).detach();
	std::thread([this] { this->acceptProviderInput(); }).detach();
	return true;
}

void Hub::broadcast(const std::string& line) {
	std::lock_guard lock(this->subscribersMutex);
	for (auto it = this->subscribers.begin(); it != this->subscribers.end();) {
		auto& subscriber = *it;
		std::unique_lock subscriberLock(subscriber->mutex);
		if (subscriber->closed) {
			it = this->subscribers.erase(it);
			continue;
		}
		if (subscriber->queue.size() < MAX_QUEUED_EVENTS) subscriber->queue.push_back(line + "\n");
		subscriberLock.unlock();
		subscriber->ready.notify_one();
		++it;
	}
}

void Hub::setLocal(Local answer) {
	std::lock_guard lock(this->localMutex);
	this->local = std::move(answer);
}

std::string Hub::request(const std::string& text) {
	if (text.empty()) return "unknown request";
	Local answer;
	{
		std::lock_guard lock(this->localMutex);
		answer = this->local;
	}
	if (!answer) return this->forward(text);
	return answer(text, [this](const std::string& part) { return this->forward(part); });
}

std::string Hub::forward(const std::string& text) {
	const auto id = this->nextRequest++;
	std::unique_lock lock(this->providerMutex);
	if (this->providerInput == INVALID_HANDLE_VALUE) return "shell not connected";
	if (!writeAll(this->providerInput, "Q " + std::to_string(id) + " " + escapeLine(text) + "\n"))
		return "shell not connected";
	const auto pending = this->replies.try_emplace(id).first;
	const auto answered = this->replied.wait_for(lock, PROVIDER_TIMEOUT, [&] { return pending->second.has_value(); });
	auto reply = answered ? std::move(*pending->second) : std::string("shell did not answer");
	this->replies.erase(pending);
	return reply;
}

void Hub::serveAlso(const std::wstring& requestName, const std::wstring& eventName) {
	std::thread([this, requestName] { this->acceptRequests(requestName); }).detach();
	std::thread([this, eventName] { this->acceptEvents(eventName); }).detach();
}

void Hub::acceptEvents(const std::wstring& name) {
	for (;;) {
		auto* pipe = acceptOne(name, PIPE_ACCESS_OUTBOUND);
		if (pipe == INVALID_HANDLE_VALUE) {
			Sleep(500);
			continue;
		}
		auto subscriber = std::make_shared<Subscriber>();
		subscriber->pipe = pipe;
		{
			std::lock_guard lock(this->subscribersMutex);
			this->subscribers.push_back(subscriber);
		}
		std::thread([subscriber] { writeSubscriber(subscriber); }).detach();
	}
}

void Hub::writeSubscriber(const std::shared_ptr<Subscriber>& subscriber) {
	for (;;) {
		std::unique_lock lock(subscriber->mutex);
		subscriber->ready.wait(lock, [&] { return !subscriber->queue.empty(); });
		auto line = std::move(subscriber->queue.front());
		subscriber->queue.pop_front();
		lock.unlock();
		if (!writeAll(subscriber->pipe, line)) break;
	}
	std::lock_guard lock(subscriber->mutex);
	subscriber->closed = true;
	DisconnectNamedPipe(subscriber->pipe);
	CloseHandle(subscriber->pipe);
}

void Hub::acceptRequests(const std::wstring& name) {
	for (;;) {
		auto* pipe = acceptOne(name, PIPE_ACCESS_DUPLEX);
		if (pipe == INVALID_HANDLE_VALUE) {
			Sleep(500);
			continue;
		}
		std::thread([this, pipe] { this->serveRequest(pipe); }).detach();
	}
}

void Hub::serveRequest(HANDLE pipe) {
	char buffer[8192];
	DWORD read = 0;
	if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
		std::string text(buffer, read);
		while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
		writeAll(pipe, this->request(text));
		FlushFileBuffers(pipe);
	}
	DisconnectNamedPipe(pipe);
	CloseHandle(pipe);
}

void Hub::acceptProvider() {
	for (;;) {
		auto* pipe = acceptOne(providerPipe(), PIPE_ACCESS_INBOUND);
		if (pipe == INVALID_HANDLE_VALUE) {
			Sleep(500);
			continue;
		}
		std::thread([this, pipe] { this->readProvider(pipe); }).detach();
	}
}

void Hub::acceptProviderInput() {
	for (;;) {
		auto* pipe = acceptOne(providerPipe() + L"-in", PIPE_ACCESS_OUTBOUND);
		if (pipe == INVALID_HANDLE_VALUE) {
			Sleep(500);
			continue;
		}
		HANDLE previous = INVALID_HANDLE_VALUE;
		{
			std::lock_guard lock(this->providerMutex);
			previous = std::exchange(this->providerInput, pipe);
		}
		if (previous != INVALID_HANDLE_VALUE) {
			DisconnectNamedPipe(previous);
			CloseHandle(previous);
		}
	}
}

void Hub::readProvider(HANDLE pipe) {
	std::string buffer;
	std::string line;
	while (readLine(pipe, buffer, line)) {
		if (line.size() > 2 && line[0] == 'E' && line[1] == ' ') {
			this->broadcast(line.substr(2));
		} else if (line.size() > 2 && line[0] == 'R' && line[1] == ' ') {
			const auto space = line.find(' ', 2);
			if (space == std::string::npos) continue;
			unsigned long long id = 0;
			try {
				id = std::stoull(line.substr(2, space - 2));
			} catch (...) {
				continue;
			}
			{
				std::lock_guard lock(this->providerMutex);
				auto pending = this->replies.find(id);
				if (pending == this->replies.end()) continue;
				pending->second = unescapeLine(line.substr(space + 1));
			}
			this->replied.notify_all();
		}
	}
	DisconnectNamedPipe(pipe);
	CloseHandle(pipe);
}

} // namespace riceport::wm
