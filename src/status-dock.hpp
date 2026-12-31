#pragma once

#include "diagnostics.hpp"

#include <array>
#include <cstdint>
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

// Render-thread observations only. Never feed this state back to the detector.
class LoadWarning {
public:
	void observe(uint64_t now, uint64_t session, uint64_t frame, size_t depth, bool missed)
	{
		if (!session || session != session_ || now < last_ || now - last_ > 250'000'000)
			*this = {};
		if (!session)
			return;
		session_ = session;
		last_ = now;
		if (missed && frame != lastMiss_) {
			lastMiss_ = frame;
			misses_ = {misses_[1], misses_[2], now};
			if (misses_[0] && now - misses_[0] <= second)
				active_ = true;
		}
		if (depth >= 6) {
			if (!high_)
				high_ = now;
			if (now - high_ >= second / 2)
				active_ = true;
		} else {
			high_ = 0;
		}
		if (missed || depth > 2)
			quiet_ = 0;
		else if (!quiet_)
			quiet_ = now;
		else if (now - quiet_ >= 3 * second)
			active_ = false;
	}

	bool active() const { return active_; }

private:
	static constexpr uint64_t second = 1'000'000'000;
	std::array<uint64_t, 3> misses_{};
	uint64_t last_{}, session_{}, high_{}, quiet_{}, lastMiss_{};
	bool active_{};
};

inline ProtectionStatus protectionStatus(bool enabled, bool active, bool ineffectiveBlur, std::string_view output,
                                         bool blurred, bool loadWarning = false)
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
	if (output == "Status.Clear" && loadWarning)
		return {ProtectionColor::overload, "Dock.HighLoad"};
	if (output == "Status.Clear")
		return {ProtectionColor::automatic, "Dock.Automatic"};
	for (const auto *key : {"Status.Warming", "Status.Switch", "Status.ModelLoading", "Status.Window"}) {
		if (output == key)
			return {ProtectionColor::inactive, key};
	}
	for (const auto *key : {"Status.SettingsError", "Status.ModelPath", "Status.ModelError", "Status.Source", "Status.Graphics",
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
