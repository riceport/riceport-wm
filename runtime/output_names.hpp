#pragma once

#include <algorithm>
#include <vector>

#include <qguiapplication.h>
#include <qhash.h>
#include <qlist.h>
#include <qrect.h>
#include <qscreen.h>
#include <qstring.h>
#include <qt_windows.h>

namespace riceport::outputs {

struct Output {
	QString friendlyName;
	QString gdiDevice;
	QString name;
};

inline QString connectorPrefix(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY technology) {
	switch (technology) {
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: return QStringLiteral("DP");
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI: return QStringLiteral("HDMI-A");
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI: return QStringLiteral("DVI-D");
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15: return QStringLiteral("VGA");
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED: return QStringLiteral("eDP");
	case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST: return QStringLiteral("WL");
	default: return QStringLiteral("Unknown");
	}
}

inline QList<Output> activeOutputs() {
	UINT32 pathCount = 0;
	UINT32 modeCount = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return {};
	std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr)
	    != ERROR_SUCCESS)
	{
		return {};
	}
	paths.resize(pathCount);

	struct Entry {
		Output output;
		QString prefix;
		LUID adapter;
		UINT32 target;
	};
	std::vector<Entry> entries;
	for (const auto& path: paths) {
		DISPLAYCONFIG_TARGET_DEVICE_NAME target {};
		target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
		target.header.size = sizeof(target);
		target.header.adapterId = path.targetInfo.adapterId;
		target.header.id = path.targetInfo.id;
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source {};
		source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		source.header.size = sizeof(source);
		source.header.adapterId = path.sourceInfo.adapterId;
		source.header.id = path.sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) continue;
		if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
		entries.push_back({
		    .output =
		        {
		            .friendlyName = QString::fromWCharArray(target.monitorFriendlyDeviceName),
		            .gdiDevice = QString::fromWCharArray(source.viewGdiDeviceName),
		            .name = {},
		        },
		    .prefix = connectorPrefix(path.targetInfo.outputTechnology),
		    .adapter = path.targetInfo.adapterId,
		    .target = path.targetInfo.id,
		});
	}

	std::ranges::stable_sort(entries, [](const Entry& a, const Entry& b) {
		if (a.adapter.HighPart != b.adapter.HighPart) return a.adapter.HighPart < b.adapter.HighPart;
		if (a.adapter.LowPart != b.adapter.LowPart) return a.adapter.LowPart < b.adapter.LowPart;
		return a.target < b.target;
	});

	QHash<QString, int> counts;
	QList<Output> outputs;
	for (auto& entry: entries) {
		entry.output.name = entry.prefix + '-' + QString::number(++counts[entry.prefix]);
		outputs.append(entry.output);
	}
	return outputs;
}

inline QString gdiDeviceOf(const QScreen* screen) {
	struct Search {
		QPoint center;
		QString device;
	} search {.center = screen->geometry().center() * screen->devicePixelRatio(), .device = {}};
	EnumDisplayMonitors(
	    nullptr,
	    nullptr,
	    [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
		    auto* search = reinterpret_cast<Search*>(data); // NOLINT(performance-no-int-to-ptr)
		    MONITORINFOEXW info {};
		    info.cbSize = sizeof(info);
		    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
		    const POINT point {.x = search->center.x(), .y = search->center.y()};
		    if (!PtInRect(&info.rcMonitor, point)) return TRUE;
		    search->device = QString::fromWCharArray(info.szDevice);
		    return FALSE;
	    },
	    reinterpret_cast<LPARAM>(&search)
	);
	return search.device;
}

inline QString resolveName(const QScreen* screen) {
	const auto outputs = activeOutputs();
	const auto device = gdiDeviceOf(screen);
	for (const auto& output: outputs) {
		if (!device.isEmpty() && output.gdiDevice.compare(device, Qt::CaseInsensitive) == 0) return output.name;
	}
	const auto byName = std::ranges::count_if(outputs, [screen](const Output& output) {
		return output.friendlyName == screen->name();
	});
	if (byName == 1) {
		for (const auto& output: outputs) {
			if (output.friendlyName == screen->name()) return output.name;
		}
	}
	return screen->name();
}

inline QString name(const QScreen* screen) {
	if (screen == nullptr) return {};
	struct Cached {
		QString name;
		QString qtName;
		QRect geometry;
		ULONGLONG at = 0;
	};
	static QHash<const QScreen*, Cached> cache; // NOLINT
	const auto now = GetTickCount64();
	auto& entry = cache[screen];
	if (entry.at != 0 && now - entry.at < 2000 && entry.qtName == screen->name() && entry.geometry == screen->geometry()) {
		return entry.name;
	}
	entry = {.name = resolveName(screen), .qtName = screen->name(), .geometry = screen->geometry(), .at = now};
	return entry.name;
}

inline QScreen* screenNamed(const QString& wanted) {
	if (wanted.isEmpty()) return nullptr;
	for (auto* screen: QGuiApplication::screens()) {
		if (screen->name() == wanted || name(screen) == wanted) return screen;
	}
	return nullptr;
}

} // namespace riceport::outputs
