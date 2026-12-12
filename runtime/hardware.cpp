#include "hardware.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <qt_windows.h>
#include <dxgi1_2.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <wrl/client.h>

#include <qelapsedtimer.h>
#include <qhash.h>
#include <qmath.h>
#include <qregularexpression.h>

using namespace Qt::StringLiterals;

namespace riceport::runtime {

namespace {

constexpr auto drmRoot = u"/sys/class/drm";

struct Adapter {
	QString counterId;
	UINT vendor;
	UINT device;
};

QString luidCounterId(const LUID& luid) {
	return u"_luid_0x%1_0x%2_"_s.arg(static_cast<quint32>(luid.HighPart), 8, 16, u'0')
	    .arg(luid.LowPart, 8, 16, u'0');
}

const QList<Adapter>& adapters() {
	static const auto result = [] {
		QList<Adapter> result;
		Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return result;
		for (UINT index = 0;; ++index) {
			Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapters1(index, &adapter))) break;
			DXGI_ADAPTER_DESC1 desc {};
			if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
				result.append({luidCounterId(desc.AdapterLuid), desc.VendorId, desc.DeviceId});
			}
		}
		return result;
	}();
	return result;
}

struct DrmPath {
	int index = -1;
	QString leaf;
};

DrmPath parseDrmPath(const QString& path) {
	static const QRegularExpression pattern(uR"(^/sys/class/drm/card(\d+)(?:/(device)(?:/(gpu_busy_percent|vendor|device))?)?$)"_s);
	const auto match = pattern.match(path);
	if (!match.hasMatch()) return {};
	bool ok = false;
	const auto index = match.captured(1).toInt(&ok);
	if (!ok || index >= adapters().size()) return {};
	return {index, match.captured(3).isEmpty() ? match.captured(2) : u"device/"_s + match.captured(3)};
}

// Setting the counters up takes half a second (PDH looks the counter set up by name): on a thread of its own, or the
// shell would stand still the first time a dot looks for the GPU's busy file.
class GpuCounters {
public:
	GpuCounters() {
		std::thread([this] {
			PDH_HQUERY made = nullptr;
			PDH_HCOUNTER madeCounter = nullptr;
			if (PdhOpenQueryW(nullptr, 0, &made) == ERROR_SUCCESS
			    && PdhAddEnglishCounterW(made, L"\\GPU Engine(*)\\Utilization Percentage", 0, &madeCounter) == ERROR_SUCCESS)
				PdhCollectQueryData(made);
			else madeCounter = nullptr;
			std::lock_guard lock(mutex);
			query = made;
			counter = madeCounter;
			interval.start();
			ready = true;
		}).detach();
	}

	// It lives as long as the process: the thread setting it up may outlast any owner.
	~GpuCounters() = default;

	// Before they are set up, there: Windows 10 and later always have them. Reading gives nothing until then.
	bool available() const { return !ready || counter != nullptr; }

	std::optional<int> usage(const QString& id) {
		std::lock_guard lock(mutex);
		if (!ready || counter == nullptr) return std::nullopt;
		if (interval.elapsed() >= 250) {
			interval.restart();
			if (PdhCollectQueryData(query) != ERROR_SUCCESS) return std::nullopt;
			readCounters();
		}
		if (!sampled) return std::nullopt;
		return qRound(std::clamp(percentages.value(id), 0.0, 100.0));
	}

private:
	void readCounters() {
		DWORD size = 0;
		DWORD count = 0;
		auto status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, nullptr);
		percentages.clear();
		sampled = false;
		if (status == PDH_NO_DATA || (status == ERROR_SUCCESS && count == 0)) {
			sampled = true;
			return;
		}
		if (status != PDH_MORE_DATA || size == 0) return;
		std::vector<std::max_align_t> buffer((size + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
		if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, items) != ERROR_SUCCESS)
			return;

		static const QRegularExpression enginePattern(uR"((_luid_0x[0-9a-f]{8}_0x[0-9a-f]{8}_)(phys_\d+_eng_\d+)_)"_s);
		QHash<QString, QHash<QString, double>> engines;
		for (DWORD index = 0; index < count; ++index) {
			const auto& item = items[index];
			const auto& value = item.FmtValue;
			if (!item.szName || (value.CStatus != PDH_CSTATUS_VALID_DATA && value.CStatus != PDH_CSTATUS_NEW_DATA)
			    || !std::isfinite(value.doubleValue) || value.doubleValue < 0) continue;
			const auto match = enginePattern.match(QString::fromWCharArray(item.szName).toLower());
			if (match.hasMatch()) engines[match.captured(1)][match.captured(2)] += value.doubleValue;
		}
		for (auto it = engines.cbegin(); it != engines.cend(); ++it) {
			percentages.insert(it.key(), *std::max_element(it->cbegin(), it->cend()));
		}
		sampled = true;
	}

	PDH_HQUERY query = nullptr;
	PDH_HCOUNTER counter = nullptr;
	std::atomic<bool> ready = false;
	QElapsedTimer interval;
	QHash<QString, double> percentages;
	bool sampled = false;
	std::mutex mutex;
};

GpuCounters& gpuCounters() {
	static auto* counters = new GpuCounters();
	return *counters;
}

}

QByteArray cpuInfo() {
	const auto count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	QByteArray out;
	for (DWORD index = 0; index < count; ++index) {
		const auto key = u"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\%1"_s.arg(index).toStdWString();
		wchar_t model[256] {};
		DWORD size = sizeof(model);
		if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, model, &size)
		    != ERROR_SUCCESS) continue;
		out += "processor\t: " + QByteArray::number(index) + "\nmodel name\t: "
		    + QString::fromWCharArray(model).trimmed().toLatin1() + "\n\n";
	}
	return out;
}

bool isDrmPath(const QString& path) {
	return path == drmRoot || path.startsWith(u"/sys/class/drm/"_s);
}

bool drmPathExists(const QString& path) {
	if (path == drmRoot) return true;
	const auto location = parseDrmPath(path);
	if (location.index < 0) return false;
	return location.leaf != u"device/gpu_busy_percent" || gpuCounters().available();
}

bool drmDirectory(const QString& path) {
	if (path == drmRoot) return true;
	const auto location = parseDrmPath(path);
	return location.index >= 0 && (location.leaf.isEmpty() || location.leaf == u"device");
}

QStringList drmEntries(const QString& path) {
	if (path == drmRoot) {
		QStringList names;
		for (qsizetype i = 0; i < adapters().size(); ++i) names.append(u"card%1"_s.arg(i));
		return names;
	}
	const auto location = parseDrmPath(path);
	if (location.index < 0) return {};
	if (location.leaf.isEmpty()) return {u"device"_s};
	if (location.leaf != u"device") return {};
	QStringList names {u"vendor"_s, u"device"_s};
	if (gpuCounters().available()) names.append(u"gpu_busy_percent"_s);
	return names;
}

bool readDrmFile(const QString& path, QByteArray& data) {
	const auto location = parseDrmPath(path);
	if (location.index < 0) return false;
	const auto& adapter = adapters().at(location.index);
	if (location.leaf == u"device/vendor" || location.leaf == u"device/device") {
		const auto id = location.leaf == u"device/vendor" ? adapter.vendor : adapter.device;
		data = "0x" + QByteArray::number(id, 16).rightJustified(4, '0') + '\n';
		return true;
	}
	if (location.leaf != u"device/gpu_busy_percent") return false;
	const auto percent = gpuCounters().usage(adapter.counterId);
	if (!percent) return false;
	data = QByteArray::number(*percent) + '\n';
	return true;
}

}
