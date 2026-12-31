#include "status-dock.hpp"

#include <iostream>

int main()
{
	using namespace censor;
	LoadWarning load;
	auto step = [&](uint64_t ms, uint64_t sequence, size_t depth, bool missed = false) {
		load.observe(ms * 1'000'000, 1, sequence, depth, missed);
		return load.active();
	};
	if (step(10, 1, 0, true) || step(20, 1, 0, true) || step(30, 2, 0, true) || !step(40, 3, 0, true))
		return 2;
	for (unsigned t = 50; t < 3050; t += 100)
		if (!step(t, t, 2))
			return 3;
	if (step(3050, 3050, 2) || step(3100, 3100, 6) || step(3350, 3350, 8) || !step(3600, 3600, 6))
		return 4;
	load.observe(3'610'000'000, 2, 1, 0, false);
	if (load.active() || protectionStatus(true, true, false, "Status.Clear", false, true).color !=
				 ProtectionColor::overload)
		return 5;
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
		if (std::string_view(test.label) != "Dock.Automatic" &&
		    test.label != protectionStatus(test.enabled, test.active, test.zeroBlur, test.output, test.blurred, true).text)
			return 6;
		const auto state = protectionStatus(test.enabled, test.active, test.zeroBlur, test.output, test.blurred);
		if (state.color != test.color || state.text != test.label) {
			std::cerr << "Unexpected dock status for " << test.output << ": " << state.text << '\n';
			return 1;
		}
	}
}
