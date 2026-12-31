#include "status-dock.hpp"

#include <iostream>

int main()
{
	using namespace censor;
	struct Case {
		bool enabled;
		bool active;
		bool zeroBlur;
		const char *output;
		ProtectionColor color;
		std::string_view label;
		bool blurred{};
	};
	const Case states[] = {
		{true, true, false, "Status.Clear", ProtectionColor::automatic, "Dock.Automatic"},
		{true, true, false, "Status.Detected", ProtectionColor::detected, "Dock.DetectedBlurred", true},
		{true, true, false, "Status.Detected", ProtectionColor::detected, "Dock.DetectedHidden"},
		{true, true, false, "Status.Hold", ProtectionColor::detected, "Status.Hold"},
		{true, true, false, "Status.Lead", ProtectionColor::detected, "Status.Lead"},
		{true, true, false, "Status.Overloaded", ProtectionColor::overload, "Status.Overloaded"},
		{true, true, false, "Status.ModelError", ProtectionColor::error, "Status.ModelError"},
		{true, true, false, "Status.Awaiting", ProtectionColor::error, "Status.Awaiting"},
		{true, true, true, "Status.Clear", ProtectionColor::error, "Dock.ZeroBlur"},
		{true, true, true, "Status.Manual", ProtectionColor::manual, "Status.Manual", true},
		{true, true, false, "Status.Manual", ProtectionColor::manual, "Status.Manual"},
		{true, true, false, "Status.ManualLive", ProtectionColor::inactive, "Dock.ManualLive"},
		{true, true, false, "Status.Warming", ProtectionColor::inactive, "Status.Warming"},
		{false, true, false, "Status.Clear", ProtectionColor::inactive, "Dock.Disabled"},
		{true, false, false, "Status.Clear", ProtectionColor::inactive, "Dock.Inactive"},
	};
	for (const auto &test : states) {
		const auto state = protectionStatus(test.enabled, test.active, test.zeroBlur, test.output, test.blurred);
		if (state.color != test.color || state.text != test.label) {
			std::cerr << "Unexpected dock status for " << test.output << ": " << state.text << '\n';
			return 1;
		}
	}
}
