#include "diagnostics.hpp"

#include <obs.h>
#include <util/platform.h>

#include <barrier>
#include <chrono>
#include <iostream>
#include <thread>

namespace {

bool checkCounters()
{
	using namespace censor;
	SessionCounters counters;
	using K = DiagnosticKind;
	const auto event = [&](K kind, std::uint64_t value = 0, std::uint64_t atMs = 0) {
		counters.observe({atMs * 1'000'000, 1, kind, {}, value});
	};
	event(K::detectionBegin);
	event(K::result, unsigned(Decision::blocked));
	event(K::result, unsigned(Decision::blocked));
	event(K::detectionEnd);
	event(K::detectionBegin);
	event(K::result, unsigned(Decision::blocked));
	event(K::analysisTime, 2'000'000);
	event(K::analysisTime, 4'000'000);
	event(K::skipped);
	event(K::emergency);
	event(K::output, 1, 100);
	event(K::output, 1, 120);
	event(K::output, 0, 140);
	event(K::output, 1, 160);
	event(K::output, 0, 800);
	counters.tick(2.);
	const auto &t = counters.total;
	if (t.episodes != 2 || t.positiveFrames != 3 || t.blurredNs != 40'000'000 ||
	    t.skipped != 1 || t.emergency != 1 || t.analysesPerSecond != 1. || t.meanAnalysisMs != 3.)
		return false;
	counters.tick(1.);
	return t.analysesPerSecond == 0. && t.meanAnalysisMs == 3. && t.episodes == 2;
}

bool checkConcurrentProducers()
{
	using namespace censor;
	Diagnostics diagnostics;
	diagnostics.startService();
	constexpr int producers = 4, perSource = 768;
	std::array<std::uint64_t, producers> ids{};
	std::array<std::thread, producers> writers;
	std::barrier start(producers);
	for (int n = 0; n < producers; ++n) {
		ids[n] = diagnostics.allocateSource();
		writers[n] = std::thread([&, n] {
			start.arrive_and_wait();
			for (int i = 0; i < perSource; ++i)
				diagnostics.push({os_gettime_ns(), ids[n], DiagnosticKind::analysisTime, {},
						  std::uint64_t(n + 1) * 1'000'000});
		});
	}
	for (auto &writer : writers)
		writer.join();
	diagnostics.stopService();
	const auto sample = diagnostics.latest();
	std::cout << "Concurrent events: " << sample.analyzed << " processed, " << sample.lost << " lost\n";
	for (int n = 0; n < producers; ++n) {
		const auto counters = diagnostics.session(ids[n]);
		if (!counters || counters->analyzed != perSource || counters->meanAnalysisMs != n + 1)
			return false;
	}
	return sample.lost == 0;
}

bool checkQueue()
{
	using namespace censor;
	Diagnostics diagnostics;
	diagnostics.startService();
	const auto source = diagnostics.allocateSource();
	const auto now = os_gettime_ns();
	for (int i = 0; i < 10'000; ++i) {
		const Frame frame{{1, std::uint64_t(i + 1)}, now, 0};
		diagnostics.push({now, source, DiagnosticKind::analysisTime, frame, 2'000'000});
	}
	for (int attempt = 0; attempt < 30; ++attempt) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		const auto sample = diagnostics.latest();
		if (!sample.analyzed)
			continue;
		const auto &inference = sample.timing[2].ms;
		// Once the full batch has been consumed, the first slot must be usable again.
		diagnostics.push({os_gettime_ns(), source, DiagnosticKind::analysisTime, {}, 3'000'000});
		diagnostics.stopService();
		const auto counters = diagnostics.session(source);
		return diagnostics.state() == RecordingState::idle && sample.lost == 5904 &&
		       sample.analyzed == 4096 && counters && counters->analyzed == 4097 && counters->lost == sample.lost &&
		       inference && (*inference)[0] == 2.0 &&
		       (*inference)[3] == 2.0 && (*inference)[4] == 2.0;
	}
	return false;
}

} // namespace

bool checkExport(const std::filesystem::path &path)
{
	using namespace censor;
	Diagnostics d;
	d.startService();
	const auto source = d.allocateSource();
	d.startRecording(path);
	for (int i = 0; i < 30 && d.state() == RecordingState::starting; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	if (d.state() != RecordingState::recording) return false;
	const auto now = os_gettime_ns();
	const Frame frame{{1, 1}, now - 2'000'000'000, 0};
	d.push({now, source, DiagnosticKind::settings, {}, (50ull << 32) | (320ull << 16) | 85, (1000 << 16) | 2000});
#ifdef BG_NV12_BUFFER
	d.push({now, source, DiagnosticKind::bufferFormat, {}, 2});
	d.push({now, source, DiagnosticKind::bufferFormat, {}, 1, 1});
#else
	d.push({now, source, DiagnosticKind::bufferFormat, {}, 1});
#endif
	d.push({now, source, DiagnosticKind::analysisTime, frame, 3'000'000});
	d.push({now, source, DiagnosticKind::result, frame, 2});
	d.push({now, source, DiagnosticKind::output, frame, 1});
	d.push({now, source, DiagnosticKind::deadline, frame});
	for (int i = 0; i < 30 && d.session(source)->analyzed == 0; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	if (d.session(source)->analyzed != 1 || d.session(source)->positiveFrames != 1)
		return false;
	d.resetSession();
	if (d.session(source)->analyzed || d.session(source)->positiveFrames ||
	    d.state() != RecordingState::recording)
		return false;
	d.releaseSource(source);
	if (d.session(source))
		return false;
	d.stopRecording();
	for (int i = 0; i < 50 && d.state() == RecordingState::stopping; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	return d.state() == RecordingState::saved;
}

int main()
{
	if (!obs_startup("en-US", nullptr, nullptr))
		return 1;
	const bool ok = checkConcurrentProducers() && checkCounters() && checkQueue() && checkExport("diagnostics-test");
	obs_shutdown();
	if (!ok)
		std::cerr << "Diagnostics queue or timing aggregation failed.\n";
	return ok ? 0 : 1;
}
