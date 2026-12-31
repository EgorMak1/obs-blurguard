#pragma once

#include "diagnostics.hpp"

#include <string>
#include <string_view>
#include <vector>

class QWidget;

namespace censor {

enum class ProtectionColor { automatic, detected, overload, error, manual, inactive };

struct ProtectionStatus {
	ProtectionColor color;
	const char *text;
};

inline ProtectionStatus protectionStatus(bool enabled, bool active, bool ineffectiveBlur, std::string_view output,
                                         bool blurred)
{
	if (!enabled)
		return {ProtectionColor::inactive, "Dock.Disabled"};
	if (!active)
		return {ProtectionColor::inactive, "Dock.Inactive"};
	if (output == "Status.Manual")
		return {ProtectionColor::manual, "Status.Manual"};
	if (output == "Status.Overloaded")
		return {ProtectionColor::overload, "Status.Overloaded"};
	if (output == "Status.ManualLive")
		return {ProtectionColor::inactive, "Dock.ManualLive"};
	if (output == "Status.ZeroBlur" || ineffectiveBlur)
		return {ProtectionColor::error, "Dock.ZeroBlur"};
	if (output == "Status.Detected")
		return {ProtectionColor::detected, blurred ? "Dock.DetectedBlurred" : "Dock.DetectedHidden"};
	if (output == "Status.Lead")
		return {ProtectionColor::detected, "Status.Lead"};
	if (output == "Status.Hold")
		return {ProtectionColor::detected, "Status.Hold"};
	if (output == "Status.Clear")
		return {ProtectionColor::automatic, "Dock.Automatic"};
	for (const auto *key : {"Status.Warming", "Status.Switch", "Status.ModelLoading", "Status.Window"}) {
		if (output == key)
			return {ProtectionColor::inactive, key};
	}
	for (const auto *key : {"Status.ModelPath", "Status.ModelError", "Status.Source", "Status.Graphics",
				"Status.Awaiting", "Status.Stale", "Status.Unavailable"}) {
		if (output == key)
			return {ProtectionColor::error, key};
	}
	return {ProtectionColor::error, "Status.Unavailable"};
}

struct DockFilter {
	std::string id;
	std::string name;
	bool active;
	ProtectionStatus status;
};

struct ProtectionCheck {
	std::string details;
	std::filesystem::path modelPath;
	bool fast{};
};

struct DockCallbacks {
	std::vector<DockFilter> (*filters)();
	std::string (*details)(const char *id);
	RecordingState (*recording)();
	const char *(*recordingText)();
	std::string (*diagnosticsFolder)();
	void (*startDiagnostics)();
	void (*stopDiagnostics)();
	void (*resetStatistics)();
	bool (*paused)();
	void (*setPaused)(bool);
	bool (*manual)();
	void (*setManual)(bool);
	std::optional<ProtectionCheck> (*inspectProtection)(const char *id);
	bool (*resetFilter)(const char *id);
};

QWidget *createStatusDockContent(DockCallbacks callbacks);
void createStatusDock(void *frontendLibrary, DockCallbacks callbacks);
void destroyStatusDock();

} // namespace censor
