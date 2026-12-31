#include "diagnostics-export.hpp"

#include <obs.h>
#include <util/platform.h>
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <string>
#include <vector>

namespace censor {
namespace {

constexpr std::uint64_t nsPerMs = 1'000'000;
constexpr std::uint64_t nsPerSecond = 1'000 * nsPerMs;

const char *eventName(DiagnosticKind kind)
{
	switch (kind) {
	case DiagnosticKind::settings: return "settings";
	case DiagnosticKind::deadline: return "decision_deadline_missed";
	case DiagnosticKind::output: return "output";
	case DiagnosticKind::result: return "analysis_result";
	case DiagnosticKind::skipped: return "processing_skipped";
	case DiagnosticKind::detectionBegin: return "detection_begin";
	case DiagnosticKind::detectionEnd: return "detection_end";
	case DiagnosticKind::blurBegin: return "blur_begin";
	case DiagnosticKind::blurEnd: return "blur_end";
	case DiagnosticKind::manualOn: return "manual_on";
	case DiagnosticKind::manualOff: return "manual_off";
	case DiagnosticKind::mode: return "mode";
	case DiagnosticKind::modelLoading: return "model_loading";
	case DiagnosticKind::modelLoaded: return "model_loaded";
	case DiagnosticKind::modelUnloaded: return "model_unloaded";
	case DiagnosticKind::error: return "error";
	case DiagnosticKind::overload: return "overload";
	case DiagnosticKind::bufferReset: return "buffer_reset";
	case DiagnosticKind::bufferFormat: return "buffer_format";
	case DiagnosticKind::size: return "source_size";
	case DiagnosticKind::sourceLost: return "source_lost";
	case DiagnosticKind::sourceRestored: return "source_restored";
	default: return nullptr;
	}
}

struct Samples {
	std::array<std::uint64_t, 4096> values;
	std::size_t count{};
	std::uint64_t lost{};

	void add(std::uint64_t ns)
	{
		if (count < values.size())
			values[count++] = ns;
		else
			++lost;
	}

	DiagnosticTiming summarize()
	{
		if (!count)
			return {};
		auto end = values.begin() + count;
		std::sort(values.begin(), end);
		double sum = 0;
		for (auto it = values.begin(); it != end; ++it)
			sum += double(*it);
		std::array result{sum / count, double(values[0]), double(values[count - 1]),
				  double(values[(count * 95 + 99) / 100 - 1]), double(values[(count * 99 + 99) / 100 - 1])};
		for (auto &ns : result)
			ns /= nsPerMs;
		return {result};
	}
};

struct Interval {
	Samples capture, prepare, analysis, waiting, blur;
	std::uint64_t analyzed{}, reused{}, skipped{}, missed{}, emergency{}, output{};

	void update(const DiagnosticEvent &event)
	{
		switch (event.kind) {
		case DiagnosticKind::capture: capture.add(event.value); break;
		case DiagnosticKind::prepare: prepare.add(event.value); break;
		case DiagnosticKind::analysisTime: analysis.add(event.value); ++analyzed; break;
		case DiagnosticKind::waiting: waiting.add(event.value); break;
		case DiagnosticKind::blurTime: blur.add(event.value); break;
		case DiagnosticKind::result: reused += event.detail != 0; break;
		case DiagnosticKind::skipped: ++skipped; break;
		case DiagnosticKind::deadline: ++missed; break;
		case DiagnosticKind::emergency: ++emergency; break;
		case DiagnosticKind::output: ++output; break;
		default: break;
		}
	}

	std::uint64_t lostSamples() const
	{
		return capture.lost + prepare.lost + analysis.lost + waiting.lost + blur.lost;
	}
};

template<typename T> void csvField(std::ostream &out, const std::optional<T> &value)
{
	out << ',';
	if (value)
		out << *value;
}

std::uint64_t fileTime(const FILETIME &value)
{
	return (std::uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

class SystemSampler {
public:
	SystemSampler()
	{
		if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS)
			return;
		add(L"\\GPU Process Memory(*)\\Dedicated Usage", processVram_);
		add(L"\\GPU Adapter Memory(*)\\Dedicated Usage", totalVram_);
		add(L"\\GPU Engine(*)\\Utilization Percentage", gpu_);
		PdhCollectQueryData(query_);
	}

	~SystemSampler()
	{
		if (query_)
			PdhCloseQuery(query_);
	}

	DiagnosticSystem read()
	{
		DiagnosticSystem sample;
		PROCESS_MEMORY_COUNTERS_EX memory{};
		memory.cb = sizeof(memory);
		if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&memory),
					 sizeof(memory))) {
			sample.ram = memory.WorkingSetSize;
			sample.privateBytes = memory.PrivateUsage;
		}
		FILETIME idle{}, kernel{}, user{}, created{}, exited{}, processKernel{}, processUser{};
		if (GetSystemTimes(&idle, &kernel, &user)) {
			const auto total = fileTime(kernel) + fileTime(user);
			const auto idleTime = fileTime(idle);
			if (previousTotal_ && total > previousTotal_ && idleTime >= previousIdle_) {
				const auto elapsed = total - previousTotal_;
				sample.systemCpu = std::clamp(100.0 - 100.0 * double(idleTime - previousIdle_) / elapsed, 0., 100.);
				if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &processKernel, &processUser)) {
					const auto process = fileTime(processKernel) + fileTime(processUser);
					if (previousProcess_ && process >= *previousProcess_)
						sample.cpu = std::clamp(100.0 * double(process - *previousProcess_) / elapsed, 0., 100.);
					previousProcess_ = process;
				} else {
					previousProcess_.reset();
				}
			} else {
				previousProcess_.reset();
			}
			previousTotal_ = total;
			previousIdle_ = idleTime;
		}
		if (const double fps = obs_get_active_fps(); fps > 0)
			sample.fps = fps;
		if (query_ && PdhCollectQueryData(query_) == ERROR_SUCCESS) {
			readCounter(processVram_, [&](std::wstring_view instance, double value) {
				if (instance.starts_with(pid_))
					sample.processVram = sample.processVram.value_or(0) + std::uint64_t(value);
			});
			readCounter(totalVram_, [&](std::wstring_view instance, double value) {
				if (instance.starts_with(L"luid_"))
					sample.totalVram = sample.totalVram.value_or(0) + std::uint64_t(value);
			});
			std::map<std::wstring, double> engines;
			readCounter(gpu_, [&](std::wstring_view instance, double value) {
				const auto luid = instance.find(L"_luid_");
				if (luid != std::wstring_view::npos)
					engines[std::wstring(instance.substr(luid))] += value;
			});
			for (const auto &[engine, value] : engines) {
				(void)engine;
				sample.gpu = std::clamp(std::max(sample.gpu.value_or(0.), value), 0., 100.);
			}
		}
		return sample;
	}

private:
	void add(const wchar_t *path, PDH_HCOUNTER &counter)
	{
		if (PdhAddEnglishCounterW(query_, path, 0, &counter) != ERROR_SUCCESS)
			counter = nullptr;
	}

	template<typename Consumer> void readCounter(PDH_HCOUNTER counter, Consumer consume)
	{
		DWORD bytes = 0, count = 0;
		if (!counter || PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != PDH_MORE_DATA ||
		    bytes > 16 * 1024 * 1024)
			return;
		buffer_.resize((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer_.data());
		if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS)
			return;
		for (DWORD i = 0; i < count; ++i) {
			const auto &item = items[i];
			if ((item.FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || item.FmtValue.CStatus == PDH_CSTATUS_NEW_DATA) &&
			    std::isfinite(item.FmtValue.doubleValue) && item.FmtValue.doubleValue >= 0)
				consume(item.szName, item.FmtValue.doubleValue);
		}
	}

	PDH_HQUERY query_{};
	PDH_HCOUNTER processVram_{}, totalVram_{}, gpu_{};
	std::vector<std::max_align_t> buffer_;
	const std::wstring pid_ = L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_";
	std::uint64_t previousTotal_{}, previousIdle_{};
	std::optional<std::uint64_t> previousProcess_;
};

struct ActiveSummary {
	std::uint64_t queued{};
	std::array<std::size_t, 4> states{};
	std::size_t sources{}, fast{}, detail{};
};

ActiveSummary summarize(std::map<std::uint64_t, DiagnosticEvent> &sources, std::uint64_t now)
{
	std::erase_if(sources, [now](const auto &item) { return item.second.at + 2 * nsPerSecond < now; });
	ActiveSummary activity;
	activity.sources = sources.size();
	for (const auto &[id, event] : sources) {
		(void)id;
		activity.queued += event.value;
		++activity.states[event.detail % activity.states.size()];
		const auto model = event.detail / activity.states.size();
		activity.fast += model == 320;
		activity.detail += model == 640;
	}
	return activity;
}

class CsvSession {
public:
	bool open(const std::filesystem::path &directory, std::uint64_t now)
	{
		close();
		std::filesystem::create_directories(directory);
		if (std::filesystem::space(directory).available < 1024ull * 1024 * 1024)
			return false;
		std::tm local{};
		const auto clock = std::time(nullptr);
		localtime_s(&local, &clock);
		char stamp[32]{};
		std::strftime(stamp, sizeof(stamp), "%Y-%m-%d-%H-%M-%S", &local);
		std::filesystem::path path;
		for (int suffix = 0; suffix < 100; ++suffix) {
			path = directory / (std::string(stamp) + "-" + std::to_string(suffix));
			if (std::filesystem::create_directory(path))
				break;
			path.clear();
		}
		if (path.empty())
			return false;
		report_ = {};
		report_.folder = path;
		report_.stamp = stamp;
		obs_get_video_info(&report_.video);
		limited_ = false;
		performance_.open(path / "performance.csv");
		events_.open(path / "events.csv");
		performance_.imbue(std::locale::classic());
		events_.imbue(std::locale::classic());
		performance_ << std::fixed << std::setprecision(3);
		events_ << std::fixed << std::setprecision(3);
		performance_ << "session_ms,monotonic_ms,interval_ms,obs_ram_bytes,obs_private_bytes,obs_vram_bytes,system_vram_bytes,"
			     "obs_cpu_percent,system_cpu_percent,busiest_gpu_engine_percent,obs_fps,analysis_queue,"
			     "active_filters,model_empty,model_loading,model_ready,model_error,model_320n,model_640m,"
			     "analyzed,reused,skipped,decision_deadlines_missed,emergency_blackouts,output_frames,lost_events,lost_samples";
		for (const char *name : {"capture", "prepare", "analysis", "decision_wait", "blur"}) {
			for (const char *stat : {"mean", "min", "max", "p95", "p99"})
				performance_ << ',' << name << '_' << stat << "_ms";
		}
		performance_ << '\n';
		events_ << "session_ms,monotonic_ms,capture_monotonic_ms,source_id,frame_session,frame_number,event,value,detail\n";
		started_ = previous_ = now;
		return good();
	}

	bool recording() const { return performance_.is_open(); }
	bool accepts(const DiagnosticEvent &entry) const { return entry.at >= started_; }

	void event(const DiagnosticEvent &entry)
	{
		report_.observe(entry);
		const auto *name = eventName(entry.kind);
		if (!name)
			return;
		events_ << double(entry.at - started_) / nsPerMs << ',' << double(entry.at) / nsPerMs << ',';
		if (entry.frame.id.sequence)
			events_ << double(entry.frame.timestamp) / nsPerMs;
		events_ << ',' << entry.source << ',';
		if (entry.frame.id.sequence)
			events_ << entry.frame.id.session << ',' << entry.frame.id.sequence;
		else
			events_ << ',';
		events_ << ',' << name << ',' << entry.value << ',' << entry.detail << '\n';
	}

	bool sample(std::uint64_t now, const DiagnosticSystem &system, const ActiveSummary &active,
		    const Interval &frames, const std::array<DiagnosticTiming, 5> &timing, std::uint64_t lost)
	{
		performance_ << double(now - started_) / nsPerMs << ',' << double(now) / nsPerMs << ','
			     << double(now - previous_) / nsPerMs;
		previous_ = now;
		csvField(performance_, system.ram);
		csvField(performance_, system.privateBytes);
		csvField(performance_, system.processVram);
		csvField(performance_, system.totalVram);
		csvField(performance_, system.cpu);
		csvField(performance_, system.systemCpu);
		csvField(performance_, system.gpu);
		csvField(performance_, system.fps);
		performance_ << ',' << active.queued << ',' << active.sources;
		for (auto count : active.states)
			performance_ << ',' << count;
		performance_ << ',' << active.fast << ',' << active.detail << ',' << frames.analyzed << ',' << frames.reused
			     << ',' << frames.skipped << ',' << frames.missed << ',' << frames.emergency << ','
			     << frames.output << ',' << lost << ',' << frames.lostSamples();
		for (const auto &sample : timing) {
			if (sample.ms) {
				for (double ms : *sample.ms)
					performance_ << ',' << ms;
			} else {
				performance_ << ",,,,,";
			}
		}
		performance_ << '\n';
		report_.durationMs = (now - started_) / nsPerMs;
		report_.analyzed += frames.analyzed;
		report_.reused += frames.reused;
		report_.skipped += frames.skipped;
		report_.missed += frames.missed;
		report_.emergency += frames.emergency;
		report_.output += frames.output;
		report_.lost += lost;
		report_.lostSamples += frames.lostSamples();
		report_.ram.add(system.ram);
		report_.privateMemory.add(system.privateBytes);
		report_.vram.add(system.processVram);
		report_.cpu.add(system.cpu);
		report_.gpu.add(system.gpu);
		performance_.flush();
		events_.flush();
		std::error_code ec;
		const auto free = std::filesystem::space(report_.folder, ec).available;
		limited_ = ec || free < 1024ull * 1024 * 1024 ||
			std::streamoff(events_.tellp()) + std::streamoff(performance_.tellp()) >= 512ll * 1024 * 1024;
		return good();
	}

	bool limited() const { return limited_ && recording(); }

	RecordingState finish()
	{
		if (!recording()) return RecordingState::idle;
		performance_.close();
		events_.close();
		try {
			if (good() && report_.save(limited_))
				return limited_ ? RecordingState::limited : RecordingState::saved;
		} catch (const std::exception &) {
			// Leave the flushed CSV files available for recovery.
		}
		return RecordingState::error;
	}

	void close()
	{
		performance_ = {};
		events_ = {};
	}

private:
	SessionReport report_;
	bool limited_{};
	bool good() const { return performance_.good() && events_.good(); }
	std::ofstream performance_, events_;
	std::uint64_t started_{}, previous_{};
};

} // namespace

void SessionCounters::observe(const DiagnosticEvent &event)
{
	switch (event.kind) {
	case DiagnosticKind::analysisTime:
		++total.analyzed;
		++periodAnalyses;
		analysisNs += event.value;
		break;
	case DiagnosticKind::result: total.positiveFrames += event.value == unsigned(Decision::blocked); break;
	case DiagnosticKind::detectionBegin: ++total.episodes; break;
	case DiagnosticKind::skipped: ++total.skipped; break;
	case DiagnosticKind::emergency: ++total.emergency; break;
	case DiagnosticKind::output:
		// Do not count time spent off screen or stalled between frames.
		if (previousBlurred && event.at > lastOutput && event.at - lastOutput < 250'000'000)
			total.blurredNs += event.at - lastOutput;
		lastOutput = event.at;
		previousBlurred = event.value == 1;
		break;
	default: break;
	}
}

void SessionCounters::tick(double intervalSeconds)
{
	total.analysesPerSecond = intervalSeconds > 0 ? double(periodAnalyses) / intervalSeconds : 0.;
	total.meanAnalysisMs = total.analyzed ? double(analysisNs) / double(total.analyzed) / nsPerMs : 0.;
	periodAnalyses = 0;
}

std::uint64_t Diagnostics::allocateSource()
{
	const auto id = ++lastSource_;
	std::lock_guard lock(sessionMutex_);
	sessions_.try_emplace(id);
	return id;
}

void Diagnostics::releaseSource(std::uint64_t id)
{
	std::lock_guard lock(sessionMutex_);
	sessions_.erase(id);
}

std::optional<SessionSnapshot> Diagnostics::session(std::uint64_t id) const
{
	std::lock_guard lock(sessionMutex_);
	const auto entry = sessions_.find(id);
	if (entry == sessions_.end())
		return std::nullopt;
	auto sample = entry->second.total;
	sample.elapsedNs = sessionStart_ ? os_gettime_ns() - sessionStart_ : 0;
	sample.lost = lost_.load(std::memory_order_relaxed) - sessionLost_;
	return sample;
}

void Diagnostics::resetSession()
{
	std::lock_guard lock(sessionMutex_);
	sessionStart_ = os_gettime_ns();
	sessionLost_ = lost_.load(std::memory_order_relaxed);
	for (auto &[id, counters] : sessions_) {
		(void)id;
		counters = {};
	}
}

Diagnostics::~Diagnostics() { stopService(); }

void Diagnostics::startService() noexcept
{
	if (running_.exchange(true))
		return;
	try {
		resetSession();
		thread_ = std::thread([this] { run(); });
	} catch (...) {
		running_ = false;
		state_ = RecordingState::error;
	}
}

void Diagnostics::stopService()
{
	running_ = false;
	wake_.notify_one();
	if (thread_.joinable())
		thread_.join();
}

void Diagnostics::startRecording(const std::filesystem::path &directory)
{
	std::lock_guard lock(controlMutex_);
	if (!running_ || (state_ == RecordingState::starting || state_ == RecordingState::recording || state_ == RecordingState::stopping))
		return;
	directory_ = directory;
	state_ = RecordingState::starting;
}

void Diagnostics::stopRecording()
{
	std::lock_guard lock(controlMutex_);
	if (state_ == RecordingState::recording || state_ == RecordingState::starting)
		state_ = RecordingState::stopping;
}

DiagnosticSnapshot Diagnostics::latest() const
{
	std::lock_guard lock(controlMutex_);
	return latest_;
}

void Diagnostics::push(const DiagnosticEvent &event)
{
	if (!running_.load(std::memory_order_relaxed))
		return;
	std::uint64_t ticket;
	for (;;) {
		const auto released = tail_.load(std::memory_order_acquire);
		ticket = head_.load(std::memory_order_relaxed);
		if (ticket - released >= capacity) {
			// Don't count a stale tail as overflow if a batch was just released.
			if (released != tail_.load(std::memory_order_acquire))
				continue;
			lost_.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (head_.compare_exchange_weak(ticket, ticket + 1, std::memory_order_relaxed))
			break;
	}
	auto &slot = queue_[ticket % capacity];
	slot.event = event;
	slot.ready.store(true, std::memory_order_release);
}

void Diagnostics::run() noexcept
{
	try {
		SystemSampler sampler;
		(void)sampler.read();
		CsvSession csv;
		std::map<std::uint64_t, DiagnosticEvent> active;
		std::uint64_t lastLost = 0;
		auto previousSample = os_gettime_ns();
		auto nextSample = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		for (;;) {
			{
				std::unique_lock lock(controlMutex_);
				wake_.wait_until(lock, nextSample, [this] { return !running_; });
			}
			nextSample += std::chrono::seconds(1);
			if (nextSample < std::chrono::steady_clock::now())
				nextSample = std::chrono::steady_clock::now() + std::chrono::seconds(1);
			const auto first = tail_.load(std::memory_order_relaxed);
			const auto reserved = head_.load(std::memory_order_relaxed);
			auto end = first;
			// A producer may still be writing. Preserve FIFO order without waiting for it.
			while (end != reserved && queue_[end % capacity].ready.load(std::memory_order_acquire))
				++end;
			Interval interval;
			for (auto i = first; i != end; ++i) {
				const auto &event = queue_[i % capacity].event;
				if (event.kind == DiagnosticKind::active)
					active[event.source] = event;
				if (!csv.recording() || csv.accepts(event))
					interval.update(event);
				if (csv.recording() && csv.accepts(event))
					csv.event(event);
			}
			const auto now = os_gettime_ns();
			{
				std::lock_guard lock(sessionMutex_);
				for (auto i = first; i != end; ++i) {
					auto &slot = queue_[i % capacity];
					const auto &event = slot.event;
					slot.ready.store(false, std::memory_order_relaxed);
					if (event.at < sessionStart_)
						continue;
					const auto source = sessions_.find(event.source);
					if (source != sessions_.end())
						source->second.observe(event);
				}
				const auto began = std::max(previousSample, sessionStart_);
				const double seconds = now > began ? double(now - began) / nsPerSecond : 0.;
				for (auto &[id, counters] : sessions_) {
					(void)id;
					counters.tick(seconds);
				}
			}
			tail_.store(end, std::memory_order_release);
			const auto system = sampler.read();
			previousSample = now;
			const auto activity = summarize(active, now);
			const auto lost = lost_.load(std::memory_order_relaxed);
			const std::array timing{interval.capture.summarize(), interval.prepare.summarize(),
				interval.analysis.summarize(), interval.waiting.summarize(), interval.blur.summarize()};
			if (csv.recording() && !csv.sample(now, system, activity, interval, timing, lost - lastLost)) {
				csv.close();
				state_ = RecordingState::error;
			}
			lastLost = lost;
			std::unique_lock lock(controlMutex_);
			latest_ = {interval.analyzed, interval.reused, interval.skipped, lost, activity.sources, system, timing,
				   activity.queued, interval.missed, interval.emergency};
			if (!running_) {
				lock.unlock();
				if (csv.recording()) state_ = csv.finish();
				break;
			}
			if (state_ == RecordingState::starting) {
				const auto destination = directory_;
				lock.unlock();
				try {
					if (csv.open(destination, os_gettime_ns())) {
						auto starting = RecordingState::starting;
						state_.compare_exchange_strong(starting, RecordingState::recording);
					} else {
						csv.close();
						state_ = RecordingState::error;
					}
				} catch (const std::filesystem::filesystem_error &) {
					csv.close();
					state_ = RecordingState::error;
				}
			} else if (state_ == RecordingState::stopping || csv.limited()) {
				state_ = RecordingState::stopping;
				lock.unlock();
				state_ = csv.finish();
			}
		}
	} catch (...) {
		state_ = RecordingState::error;
		running_ = false;
	}
}

} // namespace censor
