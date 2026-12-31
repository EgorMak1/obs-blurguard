#pragma once

#include "timeline.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>

namespace censor {

enum class DiagnosticKind {
	capture, prepare, analysisTime, waiting, blurTime, result, skipped, deadline, emergency, output,
	active, settings, detectionBegin, detectionEnd, blurBegin, blurEnd, manualOn, manualOff, mode,
	modelLoading, modelLoaded, modelUnloaded, error, overload, bufferReset, bufferFormat, size, sourceLost, sourceRestored
};

struct DiagnosticEvent {
	std::uint64_t at{};
	std::uint64_t source{};
	DiagnosticKind kind{};
	Frame frame{};
	std::uint64_t value{};
	std::uint64_t detail{};
};

enum class RecordingState { idle, starting, recording, stopping, saved, limited, error };

struct DiagnosticSystem {
	std::optional<std::uint64_t> ram, privateBytes, processVram, totalVram;
	std::optional<double> cpu, systemCpu, gpu, fps;
};

struct DiagnosticTiming {
	// Mean, minimum, maximum, 95th and 99th percentiles in milliseconds.
	std::optional<std::array<double, 5>> ms;
};

struct DiagnosticSnapshot {
	std::uint64_t analyzed{};
	std::uint64_t reused{};
	std::uint64_t skipped{};
	std::uint64_t lost{};
	std::size_t active{};
	DiagnosticSystem system;
	std::array<DiagnosticTiming, 5> timing;
	std::uint64_t queued{}, missed{}, emergency{};
};

struct SessionSnapshot {
	std::uint64_t elapsedNs{}, analyzed{}, positiveFrames{}, episodes{}, blurredNs{}, skipped{}, emergency{}, lost{};
	double analysesPerSecond{}, meanAnalysisMs{};
};

struct SessionCounters {
	void observe(const DiagnosticEvent &event);
	void tick(double intervalSeconds);

	SessionSnapshot total;

private:
	std::uint64_t periodAnalyses{}, analysisNs{}, lastOutput{};
	bool previousBlurred{};
};

class Diagnostics {
public:
	~Diagnostics();
	void startService() noexcept;
	void stopService();
	void startRecording(const std::filesystem::path &directory);
	void stopRecording();
	RecordingState state() const { return state_.load(); }
	DiagnosticSnapshot latest() const;

	std::uint64_t allocateSource();
	void releaseSource(std::uint64_t id);
	std::optional<SessionSnapshot> session(std::uint64_t id) const;
	void resetSession();
	void push(const DiagnosticEvent &event);

private:
	void run() noexcept;
	static constexpr std::size_t capacity = 4096;
	// Producers reserve a slot, then publish its payload. Only run() releases slots.
	struct Slot {
		DiagnosticEvent event{};
		std::atomic<bool> ready{false};
	};
	std::array<Slot, capacity> queue_{};
	std::atomic<std::uint64_t> head_{}, tail_{};
	std::atomic<std::uint64_t> lost_{}, lastSource_{};
	std::atomic<RecordingState> state_{RecordingState::idle};
	std::atomic<bool> running_{false};
	mutable std::mutex sessionMutex_;
	std::map<std::uint64_t, SessionCounters> sessions_;
	std::uint64_t sessionStart_{}, sessionLost_{};
	mutable std::mutex controlMutex_;
	std::condition_variable wake_;
	std::filesystem::path directory_;
	DiagnosticSnapshot latest_{};
	std::thread thread_;
};

} // namespace censor
