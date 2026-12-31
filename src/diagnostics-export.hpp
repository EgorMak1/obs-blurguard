#pragma once
#include "diagnostics.hpp"
#include <obs.h>
#include <map>
#include <string>

namespace censor {

struct Range {
	std::optional<double> first, last, peak;
	template<class T> void add(std::optional<T> value)
	{
		if (!value) return;
		const double v = static_cast<double>(*value);
		if (!first) first = v;
		last = v;
		if (!peak || v > *peak) peak = v;
	}
};

struct SessionReport {
	std::filesystem::path folder;
	std::string stamp;
	obs_video_info video{};
	std::uint64_t durationMs{}, analyzed{}, reused{}, skipped{}, missed{}, emergency{}, output{}, errors{},
		lost{}, lostSamples{}, blocked{}, blurred{}, black{}, settingsDropped{};
	double analysisNs{}, longestNs{};
	bool sawBgra{}, sawNv12{};
	Range ram, vram, privateMemory, cpu, gpu;
	std::map<std::uint64_t, DiagnosticEvent> settings;
	void observe(const DiagnosticEvent &event);
	bool save(bool limited) const;
};

} // namespace censor
