#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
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

private:
	struct Subscriber {
		HANDLE pipe = INVALID_HANDLE_VALUE;
		std::mutex mutex;
		std::condition_variable ready;
		std::deque<std::string> queue;
		bool closed = false;
	};

	void acceptEvents();
	void acceptRequests();
	void acceptProvider();
	void acceptProviderInput();
	void serveRequest(HANDLE pipe);
	void readProvider(HANDLE pipe);
	static void writeSubscriber(const std::shared_ptr<Subscriber>& subscriber);

	std::mutex subscribersMutex;
	std::vector<std::shared_ptr<Subscriber>> subscribers;

	std::mutex providerMutex;
	HANDLE providerInput = INVALID_HANDLE_VALUE;
	std::condition_variable replied;
	std::map<unsigned long long, std::optional<std::string>> replies;
	std::atomic<unsigned long long> nextRequest = 1;
};

} // namespace riceport::wm
