#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace riceport::wm {

class Hub {
public:
	bool start();
	void broadcast(const std::string& line);
	std::string request(const std::string& text);
	using Forward = std::function<std::string(const std::string&)>;
	using Local = std::function<std::string(const std::string&, const Forward&)>;
	void setLocal(Local answer);
	void serveAlso(const std::wstring& requestName, const std::wstring& eventName);

private:
	struct Subscriber {
		HANDLE pipe = INVALID_HANDLE_VALUE;
		std::mutex mutex;
		std::condition_variable ready;
		std::deque<std::string> queue;
		bool closed = false;
	};

	void acceptEvents(const std::wstring& name);
	void acceptRequests(const std::wstring& name);
	void acceptProvider();
	void acceptProviderInput();
	void serveRequest(HANDLE pipe);
	void readProvider(HANDLE pipe);
	std::string forward(const std::string& text);
	static void writeSubscriber(const std::shared_ptr<Subscriber>& subscriber);

	std::mutex subscribersMutex;
	std::vector<std::shared_ptr<Subscriber>> subscribers;

	std::mutex localMutex;
	Local local;

	std::mutex providerMutex;
	HANDLE providerInput = INVALID_HANDLE_VALUE;
	std::condition_variable replied;
	std::map<unsigned long long, std::optional<std::string>> replies;
	std::atomic<unsigned long long> nextRequest = 1;
};

} // namespace riceport::wm
