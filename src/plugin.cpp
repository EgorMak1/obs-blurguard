#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <obs-module.h>
#include <graphics/vec4.h>
#include "blur-scale.hpp"
#include "resource-idle.hpp"
#include "global-hotkeys.hpp"
#include <graphics/vec2.h>
#include <util/bmem.h>
#include <util/platform.h>

#include "timeline.hpp"
#include "identity.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>

#ifndef OBS_CENSOR_TEST_BUILD
#include "audio-sync.hpp"
#include "detector.hpp"
#include "model-integrity.hpp"
#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <condition_variable>
#include <thread>
#include <vector>
#endif

OBS_DECLARE_MODULE()
#ifdef OBS_CENSOR_TEST_BUILD
OBS_MODULE_USE_DEFAULT_LOCALE("obs-censor-test", "en-US")
#else
OBS_MODULE_USE_DEFAULT_LOCALE("obs-censor", "en-US")
#endif

namespace {

using namespace censor;
std::atomic<bool> globalManual{false};
std::atomic<bool> globalPause{false};
constexpr const char *manualHotkeyName = "BlurGuard.GlobalManual";
constexpr const char *pauseHotkeyName = "BlurGuard.GlobalAnalysis";
obs_hotkey_id manualHotkey = OBS_INVALID_HOTKEY_ID;
obs_hotkey_id pauseHotkey = OBS_INVALID_HOTKEY_ID;

#ifndef OBS_CENSOR_TEST_BUILD
decltype(&obs_frontend_get_profile_config) frontendConfig{};
decltype(&obs_frontend_remove_event_callback) removeFrontendCallback{};

void loadGlobalBinding(config_t *config, obs_hotkey_id id, const char *name)
{
	const auto *json = config_get_string(config, "Hotkeys", name);
	auto *data = json ? obs_data_create_from_json(json) : nullptr;
	auto *bindings = data ? obs_data_get_array(data, "bindings") : nullptr;
	obs_hotkey_load(id, bindings);
	obs_data_array_release(bindings);
	obs_data_release(data);
}

void onFrontendEvent(enum obs_frontend_event event, void *)
{
	if (event != OBS_FRONTEND_EVENT_FINISHED_LOADING && event != OBS_FRONTEND_EVENT_PROFILE_CHANGED)
		return;
	if (auto *profile = frontendConfig()) {
		loadGlobalBinding(profile, manualHotkey, manualHotkeyName);
		loadGlobalBinding(profile, pauseHotkey, pauseHotkeyName);
	}
}

void connectFrontend()
{
	auto library = GetModuleHandleW(L"obs-frontend-api.dll");
	if (!library)
		return;
	frontendConfig = reinterpret_cast<decltype(frontendConfig)>(GetProcAddress(library, "obs_frontend_get_profile_config"));
	const auto add = reinterpret_cast<decltype(&obs_frontend_add_event_callback)>(
		GetProcAddress(library, "obs_frontend_add_event_callback"));
	const auto remove = reinterpret_cast<decltype(removeFrontendCallback)>(
		GetProcAddress(library, "obs_frontend_remove_event_callback"));
	if (frontendConfig && add && remove) {
		add(onFrontendEvent, nullptr);
		removeFrontendCallback = remove;
	}
}
#endif
constexpr uint32_t maxWidth = 1920;
constexpr uint32_t maxHeight = 1080;
constexpr uint64_t sessionGap = 250'000'000;

struct Size {
	uint32_t width{};
	uint32_t height{};
	bool operator==(const Size &) const = default;
};

Size fit(Size input, Size box)
{
	if (uint64_t(input.width) * box.height >= uint64_t(input.height) * box.width)
		return {box.width, std::max(1u, uint32_t(uint64_t(input.height) * box.width / input.width))};
	return {std::max(1u, uint32_t(uint64_t(input.width) * box.height / input.height)), box.height};
}

bool drawTexture(gs_texture_t *texture, Size size, bool linear)
{
	auto *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (!texture || !effect)
		return false;
	auto *image = gs_effect_get_param_by_name(effect, "image");
	if (!image)
		return false;

	const auto previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(linear);
	if (linear)
		gs_effect_set_texture_srgb(image, texture);
	else
		gs_effect_set_texture(image, texture);
	bool drawn = false;
	while (gs_effect_loop(effect, "Draw")) {
		gs_draw_sprite(texture, 0, size.width, size.height);
		drawn = true;
	}
	gs_enable_framebuffer_srgb(previous);
	return drawn;
}

void drawBlack(Size size)
{
	auto *effect = obs_get_base_effect(OBS_EFFECT_SOLID);
	if (!effect)
		return;
	auto *color = gs_effect_get_param_by_name(effect, "color");
	if (!color)
		return;
	vec4 black;
	vec4_set(&black, 0.0f, 0.0f, 0.0f, 1.0f);
	gs_effect_set_vec4(color, &black);
	gs_blend_state_push();
	gs_enable_blending(false);
	while (gs_effect_loop(effect, "Solid"))
		gs_draw_sprite(nullptr, 0, size.width, size.height);
	gs_blend_state_pop();
}

bool beginTarget(gs_texrender_t *&target, Size pixels, Size coordinates, float alpha = 1.0f)
{
	if (!target)
		target = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
	if (!target)
		return false;
	gs_texrender_reset(target);
	if (!gs_texrender_begin_with_color_space(target, pixels.width, pixels.height, GS_CS_SRGB)) {
		gs_texrender_destroy(target);
		target = nullptr;
		return false;
	}
	vec4 black;
	vec4_set(&black, 0.0f, 0.0f, 0.0f, alpha);
	gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);
	gs_ortho(0.0f, float(coordinates.width), 0.0f, float(coordinates.height), -100.0f, 100.0f);
	return true;
}

class Blur {
public:
	~Blur()
	{
		for (auto *target : targets_)
			gs_texrender_destroy(target);
		gs_effect_destroy(effect_);
	}

	bool draw(gs_texture_t *texture, Size output, int intensity)
	{
		if (!texture || !load())
			return false;
		const Size source{gs_texture_get_width(texture), gs_texture_get_height(texture)};
		const auto plan = censor::blurScale(source.width, source.height, intensity);
		const Size work{plan.width, plan.height};
		gs_blend_state_push();
		gs_enable_blending(false);
		const bool sized = source == work || renderPass(targets_[0], work, texture, "Downsample",
								0.25f / work.width, 0.25f / work.height);
		const bool ok = sized &&
			renderPass(targets_[1], work, source == work ? texture : gs_texrender_get_texture(targets_[0]),
				   "Gaussian", plan.step, 0.0f) &&
			renderPass(targets_[0], work, gs_texrender_get_texture(targets_[1]), "Gaussian", 0.0f, plan.step) &&
			drawTexture(gs_texrender_get_texture(targets_[0]), output, true);
		gs_blend_state_pop();
		return ok;
	}

private:
	bool load()
	{
		if (!attempted_) {
			attempted_ = true;
			char *path = obs_module_file("blur.effect");
			char *error = nullptr;
			effect_ = path ? gs_effect_create_from_file(path, &error) : nullptr;
			if (effect_) {
				image_ = gs_effect_get_param_by_name(effect_, "image");
				step_ = gs_effect_get_param_by_name(effect_, "sample_step");
			}
			if (!image_ || !step_)
				blog(LOG_WARNING, "[BlurGuard] Blur effect unavailable; using opaque black. %s",
				     error ? error : "");
			bfree(error);
			bfree(path);
		}
		return image_ && step_;
	}

	bool pass(gs_texture_t *texture, Size size, const char *technique, float x, float y)
	{
		if (!texture)
			return false;
		const auto previous = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(true);
		gs_effect_set_texture_srgb(image_, texture);
		vec2 step;
		vec2_set(&step, x, y);
		gs_effect_set_vec2(step_, &step);
		bool drawn = false;
		while (gs_effect_loop(effect_, technique)) {
			gs_draw_sprite(texture, 0, size.width, size.height);
			drawn = true;
		}
		gs_enable_framebuffer_srgb(previous);
		return drawn;
	}

	bool renderPass(gs_texrender_t *&target, Size size, gs_texture_t *texture,
			const char *technique, float x, float y)
	{
		if (!beginTarget(target, size, size))
			return false;
		const bool drawn = pass(texture, size, technique, x, y);
		gs_texrender_end(target);
		return drawn;
	}

	std::array<gs_texrender_t *, 2> targets_{};
	gs_effect_t *effect_{};
	gs_eparam_t *image_{};
	gs_eparam_t *step_{};
	bool attempted_{};
};

#ifndef OBS_CENSOR_TEST_BUILD

using Microsoft::WRL::ComPtr;
using Model = Detector::Model;
constexpr uint32_t inputSize = Detector::side(Model::detail);
constexpr size_t inputPixels = size_t(inputSize) * inputSize;
constexpr size_t analysisCapacity = 8;

enum class ModelState { empty, loading, ready, error };

struct Job {
	Frame frame{};
	uint64_t captureEpoch{};
	Size active{};
	bool duplicate{};
	std::vector<uint8_t> bgra;
};

struct Answer {
	Frame frame{};
	Decision decision{};
	uint64_t completed{};
	uint64_t inferenceNs{};
	bool reused{};
	Detection hit{};
};

class AnalysisWorker {
public:
	~AnalysisWorker()
	{
		stop();
		if (thread_.joinable())
			thread_.join();
	}

	// A running inference is allowed to finish. Reaping never waits for it.
	void stop()
	{
		std::lock_guard lock(mutex_);
		stopping_ = true;
		++captureEpoch_;
		queued_ = available_ = 0;
		state_ = ModelState::empty;
		wake_.notify_one();
	}

	bool configure(const char *path, Model model, int sensitivity, bool hideMaleBreast,
		       std::atomic<bool> &resetRequested, bool &restartPending)
	{
		restartPending = false;
		if (!*path) {
			stop();
			return false;
		}
		std::lock_guard lock(mutex_);
		if (thread_.joinable() && finished_.load())
			thread_.join();
		if (thread_.joinable() && stopping_) {
			restartPending = true;
			return false;
		}
		if (!thread_.joinable()) {
			stopping_ = false;
			finished_ = false;
			path_.clear();
			modelVersion_ = 0;
			try {
				thread_ = std::thread([this] { run(); });
			} catch (const std::exception &error) {
				blog(LOG_ERROR, "[BlurGuard] Analysis worker failed to start: %s", error.what());
				state_ = ModelState::error;
				return false;
			}
		}
		const bool modelChanged = path_ != path || model_ != model;
		if (!modelChanged && sensitivity_ == sensitivity && hideMaleBreast_ == hideMaleBreast)
			return false;
		resetRequested = true;
		sensitivity_ = sensitivity;
		hideMaleBreast_ = hideMaleBreast;
		++captureEpoch_;
		queued_ = available_ = 0;
		if (!modelChanged)
			return true;
		path_ = path;
		model_ = model;
		++modelVersion_;
		queued_ = available_ = 0;
		state_ = path_.empty() ? ModelState::empty : ModelState::loading;
		wake_.notify_one();
		return true;
	}

	void invalidate() { ++captureEpoch_; }
	ModelState state() const { return state_; }

	bool submit(Frame frame, Size active, const uint8_t *data, size_t pitch, bool duplicate)
	{
		std::unique_lock lock(mutex_, std::try_to_lock);
		if (!lock || state_ != ModelState::ready)
			return false;
		const auto epoch = captureEpoch_.load();
		if (queued_ && jobs_[jobStart_].captureEpoch != epoch)
			queued_ = 0;
		if (queued_ == jobs_.size())
			return false;
		auto &job = jobs_[(jobStart_ + queued_) % jobs_.size()];
		job.frame = frame;
		job.captureEpoch = epoch;
		job.active = active;
		job.duplicate = duplicate;
		for (size_t y = 0; y < active.height; ++y)
			std::memcpy(job.bgra.data() + y * inputSize * 4, data + y * pitch, active.width * 4);
		++queued_;
		lock.unlock();
		wake_.notify_one();
		return true;
	}

	template<typename Function> void consume(Function apply)
	{
		std::unique_lock lock(mutex_, std::try_to_lock);
		if (!lock)
			return;
		for (size_t i = 0; i < available_; ++i)
			apply(answers_[i]);
		available_ = 0;
	}

private:
	void run() noexcept
	{
		try {
			runLoop();
		} catch (const std::exception &error) {
			blog(LOG_ERROR, "[BlurGuard] Analysis worker stopped: %s", error.what());
			state_ = ModelState::error;
		}
		{
			std::lock_guard lock(mutex_);
			queued_ = available_ = 0;
			for (auto &job : jobs_)
				job = {};
		}
		finished_ = true;
	}

	void runLoop()
	{
		Job job;
		std::vector<float> input;
		std::unique_ptr<Detector> detector;
		uint64_t activeVersion = 0;
		Model model = Model::detail;
		FrameId previous{};
		Decision cached = Decision::pending;
		Detection cachedHit{};
		for (;;) {
			std::unique_lock lock(mutex_);
			wake_.wait(lock, [&] { return stopping_ || modelVersion_ != activeVersion || queued_; });
			if (stopping_)
				return;
			if (modelVersion_ != activeVersion) {
				activeVersion = modelVersion_;
				const auto path = path_;
				model = model_;
				previous = {};
				cached = Decision::pending;
				cachedHit = {};
				const char *name = model == Model::fast ? "320n" : "640m";
				lock.unlock();
				detector.reset();
				ModelState next = ModelState::empty;
				if (!path.empty()) {
					try {
						const std::u8string utf8(path.begin(), path.end());
						const std::filesystem::path weights(utf8);
						verifyModel(weights, model == Model::fast);
						detector = std::make_unique<Detector>(weights, model);
						const auto graph = detector->graphAssignment();
						blog(LOG_INFO, "[BlurGuard] %s loaded, DirectML nodes: %zu, other nodes: %zu", name,
						     graph.directmlNodes, graph.otherNodes);
						next = ModelState::ready;
					} catch (const std::exception &error) {
						blog(LOG_ERROR, "[BlurGuard] %s could not load: %s", name, error.what());
						next = ModelState::error;
					}
				}
				lock.lock();
				if (!stopping_ && modelVersion_ == activeVersion) {
					if (next == ModelState::ready) {
						job.bgra.resize(inputPixels * 4);
						input.resize(inputPixels * 3);
						for (auto &slot : jobs_)
							slot.bgra.resize(inputPixels * 4);
					} else {
						job = {};
						std::vector<float>().swap(input);
						for (auto &slot : jobs_)
							slot = {};
					}
					state_ = next;
				}
				continue;
			}

			std::swap(job, jobs_[jobStart_]);
			const float threshold = (100 - sensitivity_) / 100.0f;
			const bool hideMaleBreast = hideMaleBreast_;
			jobStart_ = (jobStart_ + 1) % jobs_.size();
			--queued_;
			lock.unlock();
			if (!detector || job.captureEpoch != captureEpoch_.load())
				continue;
			const auto began = os_gettime_ns();
			Decision decision = Decision::failed;
			const auto id = job.frame.id;
			const bool reuse = job.duplicate && previous.session == id.session &&
				previous.sequence + 1 == id.sequence &&
				(cached == Decision::clean || cached == Decision::blocked);
			try {
				if (reuse) {
					decision = cached;
				} else {
					cachedHit = {};
					if (prepareInput(job, input, Detector::side(model)))
						decision = detector->classify(input.data(), &cachedHit, threshold, hideMaleBreast);
				}
			} catch (const std::exception &error) {
				blog(LOG_WARNING, "[BlurGuard] Inference failed: %s", error.what());
			}
			const auto ended = os_gettime_ns();
			previous = id;
			cached = decision;
			lock.lock();
			if (modelVersion_ == activeVersion && job.captureEpoch == captureEpoch_.load() &&
			    available_ < answers_.size())
				answers_[available_++] = {job.frame, decision, ended, ended - began, reuse, cachedHit};
		}
	}

	static bool prepareInput(const Job &job, std::vector<float> &input, size_t side)
	{
		const size_t plane = side * side;
		// The scaled target is cleared with alpha=0. Only a drawn pixel from
		// the opaque capture is valid. An incomplete GPU draw is a failure.
		uint8_t alpha = 255;
		std::fill_n(input.begin(), 3 * plane, 0.0f);
		for (size_t y = 0; y < job.active.height; ++y) {
			const size_t row = y * side;
			const size_t strideOffset = y * (inputSize - side);
			for (size_t i = row; i < row + job.active.width; ++i) {
				input[i] = job.bgra[4 * (i + strideOffset) + 2] / 255.0f;
				input[plane + i] = job.bgra[4 * (i + strideOffset) + 1] / 255.0f;
				input[2 * plane + i] = job.bgra[4 * (i + strideOffset)] / 255.0f;
				alpha &= job.bgra[4 * (i + strideOffset) + 3];
			}
		}
		return alpha == 255;
	}

	std::mutex mutex_;
	std::condition_variable wake_;
	std::thread thread_;
	std::array<Job, analysisCapacity> jobs_;
	std::array<Answer, frameCapacity> answers_{};
	size_t jobStart_{};
	size_t queued_{};
	size_t available_{};
	std::string path_;
	Model model_{Model::detail};
	int sensitivity_{75};
	bool hideMaleBreast_{true};
	uint64_t modelVersion_{};
	std::atomic<uint64_t> captureEpoch_{};
	std::atomic<ModelState> state_{ModelState::empty};
	std::atomic<bool> finished_{true};
	bool stopping_{};
};

struct Readback {
	ComPtr<ID3D11Texture2D> texture;
	ComPtr<ID3D11Texture2D> full;
	std::optional<Frame> frame;
	Size active{};
};

#endif

struct TextureSlot {
	gs_texrender_t *target{};
	FrameId id{};
};

const char *reasonText(BlockReason reason)
{
	switch (reason) {
	case BlockReason::warming: return "Status.Warming";
	case BlockReason::manual: return "Status.Manual";
	case BlockReason::awaiting: return "Status.Awaiting";
	case BlockReason::unavailable: return "Status.Unavailable";
	case BlockReason::overloaded: return "Status.Overloaded";
	case BlockReason::detected: return "Status.Detected";
	case BlockReason::lead: return "Status.Lead";
	case BlockReason::hold: return "Status.Hold";
	case BlockReason::clear: return "Status.Clear";
	case BlockReason::stale: return "Status.Stale";
	}
	return "Status.Unavailable";
}

struct OutputHistory {
	Size size{};
	const char *current{"Status.Warming"};
	const char *last{};
	std::time_t changed{};
	std::time_t lastTime{};
	std::time_t hitTime{};
	Detection hit{};
	uint64_t tick{};
	uint64_t detections{};
	uint64_t failures{};
	uint64_t partialLead{};
	bool blurred{};
	bool lastBlurred{};
};

std::string clockText(std::time_t timestamp)
{
	std::tm local{};
	char buf[16]{};
	if (!timestamp || localtime_s(&local, &timestamp) != 0)
		return "—";
	std::strftime(buf, sizeof(buf), "%H:%M:%S", &local);
	return buf;
}

enum class OperatingMode { automatic, manual, switching };

class Filter {
public:
	explicit Filter(obs_source_t *source) : source_(source) {}
	~Filter()
	{
		signal_handler_disconnect(obs_source_get_signal_handler(source_), "enable", onEnabled, this);
#ifndef OBS_CENSOR_TEST_BUILD
		audio_.restore(source_);
#endif
		unregisterHotkey();
		obs_enter_graphics();
		releaseTargets();
		gs_texrender_destroy(manualTarget_);
		blur_.reset();
		obs_leave_graphics();
	}

	void initialize(obs_data_t *settings)
	{
		signal_handler_connect(obs_source_get_signal_handler(source_), "enable", onEnabled, this);
		update(settings);
	}

	void update(obs_data_t *settings)
	{
		const bool paused = globalPause.load();
		appliedGlobalPause_ = paused;
		const auto requested = wantsManualMode(obs_data_get_int(settings, "operating_mode") == 1, paused)
			? OperatingMode::manual : OperatingMode::automatic;
		if (operatingMode_.load() != requested) {
			operatingMode_ = OperatingMode::switching;
			resetRequested_ = true;
		}
		if (requested == OperatingMode::manual)
			releaseAutomaticRequested_ = true;
#ifdef OBS_CENSOR_TEST_BUILD
		if (obs_data_has_user_value(settings, "blur"))
			blurIntensity_ = static_cast<int>(std::clamp(obs_data_get_int(settings, "blur"), 0ll, 100ll));
#else
		try {
			const bool runAutomatic = requested == OperatingMode::automatic &&
				!suspended_.load() && obs_source_enabled(source_);
			if (!runAutomatic)
				audio_.restore(source_);
			else
				audio_.update(source_, obs_data_get_string(settings, "audio_source"));
			blurIntensity_ = static_cast<int>(std::clamp(obs_data_get_int(settings, "blur"), 0ll, 100ll));
			const auto duration = [](obs_data_t *data, const char *key, long long maximum) {
				return static_cast<uint32_t>(std::clamp(obs_data_get_int(data, key), 0ll, maximum));
			};
			const uint32_t lead = duration(settings, "lead_ms", 2000);
			const uint32_t hold = duration(settings, "hold_ms", 10000);
			const uint32_t intervals = (lead << 16) | hold;
			if (timingMs_.exchange(intervals) != intervals)
				resetRequested_ = true;
			// Pre-selection versions saved only the 640m path.
			if (!obs_data_has_user_value(settings, "model") &&
			    *obs_data_get_string(settings, "model_path") &&
			    !*obs_data_get_string(settings, "model_path_320"))
				obs_data_set_int(settings, "model", 640);
			const bool fast = obs_data_get_int(settings, "model") == 320;
			const auto model = fast ? Model::fast : Model::detail;
			std::string path;
			if (runAutomatic)
				path = obs_data_get_string(settings, fast ? "model_path_320" : "model_path");
			if (runAutomatic && path.empty()) {
				char *local = obs_module_file(fast ? "models/320n.onnx" : "models/640m.onnx");
				if (local) {
					std::unique_ptr<char, decltype(&bfree)> file(local, bfree);
					path = file.get();
				}
			}
			const auto sensitivity = static_cast<int>(std::clamp(obs_data_get_int(settings, "sensitivity"), 0ll, 99ll));
			bool pending = false;
			const bool configured = worker_.configure(path.c_str(), model, sensitivity,
				obs_data_get_bool(settings, "hide_male_breast"), resetRequested_, pending);
			workerRestartPending_ = pending;
			if (configured || modelSettingsError_.load()) {
				std::lock_guard lock(statusMutex_);
				history_ = {};
				changing_ = configured_;
				configured_ = true;
				history_.current = changing_ ? "Status.Switch" : "Status.ModelLoading";
				history_.changed = std::time(nullptr);
				side_ = Detector::side(model);
				resetRequested_ = true;
			}
		} catch (const std::exception &error) {
			blog(LOG_ERROR, "[BlurGuard] Model settings could not be updated: %s", error.what());
			modelSettingsError_ = true;
			operatingMode_ = requested;
			return;
		}
		modelSettingsError_ = false;
#endif
		operatingMode_ = requested;
	}

	void connectParent(obs_source_t *parent, bool attach)
	{
		if (parent && isCapture(parent)) {
			auto *handler = obs_source_get_signal_handler(parent);
			const auto event = attach ? signal_handler_connect : signal_handler_disconnect;
			event(handler, "update", onCaptureChanged, this);
			if (isWindow(parent)) {
				event(handler, "hooked", onCaptureChanged, this);
				event(handler, "unhooked", onCaptureChanged, this);
			}
			if (attach) {
				registerHotkey(parent);
#ifndef OBS_CENSOR_TEST_BUILD
				updateStoredSettings();
#endif
			} else {
				unregisterHotkey();
#ifndef OBS_CENSOR_TEST_BUILD
				audio_.restore(source_);
#endif
			}
		}
		resetRequested_ = true;
	}

	void invalidate() { resetRequested_ = true; }
	void tick()
	{
		const auto now = os_gettime_ns();
		auto *parent = obs_filter_get_parent(source_);
		const bool enabled = obs_source_enabled(source_);
		const auto lastRender = lastRenderAt_.load();
		const bool recentRender = lastRender && now >= lastRender && now - lastRender < sessionGap;
		const bool inUse = parent && (obs_source_showing(parent) || obs_source_active(parent) || recentRender);
		const bool release = resourceIdle_.shouldRelease(now, enabled, inUse);
		bool suspended = suspended_.load();
		// Once released, an inactive source stays suspended even if enabled
		// again off-screen. A view or an actual render will request it back.
		if (release && !suspended) {
			suspended_ = true;
			suspended = true;
			resetRequested_ = true;
#ifndef OBS_CENSOR_TEST_BUILD
			audio_.restore(source_);
			worker_.stop();
			workerRestartPending_ = false;
#endif
			obs_enter_graphics();
			releaseAutomaticGraphics();
			releaseManualTarget();
			blur_.reset();
			obs_leave_graphics();
			blog(LOG_INFO, "[BlurGuard] Resources released (%s)", enabled ? "hidden" : "disabled");
		}
		if (!release && enabled && inUse && suspended) {
			suspended_ = false;
			resetRequested_ = true;
			updateStoredSettings();
		}
		else if (!suspended && enabled && appliedGlobalPause_.load() != globalPause.load()) {
			updateStoredSettings();
		}
#ifndef OBS_CENSOR_TEST_BUILD
		else if (!suspended && workerRestartPending_.load())
			updateStoredSettings();
#endif
		if (releaseAutomaticRequested_.exchange(false)) {
			obs_enter_graphics();
			releaseAutomaticGraphics();
			obs_leave_graphics();
		}
	}

	std::string status() const
	{
		OutputHistory state;
#ifndef OBS_CENSOR_TEST_BUILD
		uint32_t side;
		ModelState model;
#endif
		{
			std::lock_guard lock(statusMutex_);
			state = history_;
#ifndef OBS_CENSOR_TEST_BUILD
			side = side_.load();
			model = modelSettingsError_.load() ? ModelState::error : worker_.state();
#endif
		}
		std::string text;
#ifndef OBS_CENSOR_TEST_BUILD
		text = obs_module_text(side == 320 ? "Fast" : "Detail");
		text += " · ";
		text += obs_module_text(operatingMode_.load() == OperatingMode::manual ? "Mode.Manual" : modelReason(model));
		text += "\n";
		text += obs_module_text("Capture");
		if (state.size.width && state.size.height) {
			text += std::to_string(state.size.width) + " × " + std::to_string(state.size.height);
			const bool supported = state.size.width <= maxWidth && state.size.height <= maxHeight;
			text += obs_module_text(supported ? "CompareYes" : "CompareNo");
		} else {
			text += "—";
		}
		text += "\n";
#endif
		text += obs_module_text("Current");
		text += state.tick ? clockText(state.changed) + " · " + obs_module_text(state.current)
				   : obs_module_text("NoOutput");
		if (state.blurred)
			text += obs_module_text("Blurred");
		text += "\n";
		text += obs_module_text("Last");
		text += state.last ? clockText(state.lastTime) + " · " + obs_module_text(state.last) : "—";
		if (state.lastBlurred)
			text += obs_module_text("Blurred");
		text += "\n";
		text += obs_module_text("Hit");
		if (state.hit.label) {
			char score[24]{};
			std::snprintf(score, sizeof(score), " (%.4f)", state.hit.score);
			text += clockText(state.hitTime) + " · " + state.hit.label + score;
		} else {
			text += "—";
		}
		text += "\n";
		text += obs_module_text("DetectedCount");
		text += std::to_string(state.detections);
		text += obs_module_text("FailedCount");
		text += std::to_string(state.failures);
		text += obs_module_text("PartialLead");
		text += std::to_string(state.partialLead);
		return text;
	}

	uint32_t width() const
	{
		auto *target = obs_filter_get_target(source_);
		const auto width = target ? obs_source_get_base_width(target) : 0;
		return width ? width : lastWidth_.load();
	}

	uint32_t height() const
	{
		auto *target = obs_filter_get_target(source_);
		const auto height = target ? obs_source_get_base_height(target) : 0;
		return height ? height : lastHeight_.load();
	}

	void render()
	{
		lastRenderAt_ = os_gettime_ns();
		auto *parent = obs_filter_get_parent(source_);
		const Size output{width(), height()};
		lastWidth_ = output.width;
		lastHeight_ = output.height;
		Size actual{};
		const auto mask = [&](const char *status) {
			recordOutput(status, actual, {});
			drawBlack(output);
		};
		if (suspended_.load() || appliedGlobalPause_.load() != globalPause.load()) {
			mask("Status.Warming");
			return;
		}

		if (!parent || !isCapture(parent) || obs_filter_get_target(source_) != parent) {
			clearSession();
			hooked_ = false;
			mask("Status.Source");
			return;
		}
		const auto mode = operatingMode_.load();
		if (mode == OperatingMode::switching) {
			clearSession();
			mask("Status.Switch");
			return;
		}
		if (mode == OperatingMode::manual) {
			clearSession();
			actual = {obs_source_get_base_width(parent), obs_source_get_base_height(parent)};
			if (!manualRequested() && operatingMode_.load() == OperatingMode::manual) {
				releaseManualTarget();
				obs_source_skip_video_filter(source_);
				recordOutput("Status.ManualLive", actual, {});
			} else if (operatingMode_.load() == OperatingMode::manual) {
				renderManual(parent, actual, output);
			} else {
				mask("Status.Switch");
			}
			return;
		}
		releaseManualTarget();
		const Size native{obs_source_get_base_width(parent), obs_source_get_base_height(parent)};
		const auto tick = obs_get_video_frame_time();
		const bool invalidated = resetRequested_.exchange(false);
		if (!native.width || !native.height) {
			clearSession();
			hooked_ = false;
			mask("Status.Window");
			return;
		}
		if (invalidated || tick >= hookCheckAt_) {
			// Windows Monitor Capture exposes dimensions, with no get_hooked proc.
			hooked_ = !isWindow(parent) || isHooked(parent);
			hookCheckAt_ = tick + sessionGap;
		}
		if (!hooked_) {
			clearSession();
			mask("Status.Window");
			return;
		}
		actual = native;
		if (gs_get_device_type() != GS_DEVICE_DIRECT3D_11 ||
		    obs_source_get_color_space(parent, 0, nullptr) != GS_CS_SRGB) {
			clearSession();
			mask("Status.Graphics");
			return;
		}

		if (invalidated || native != nativeSize_ || tick < lastTick_ || tick - lastTick_ > sessionGap) {
			clearSession();
			nativeSize_ = native;
		}
		const auto timing = timingMs_.load();
		timeline_.setIntervals(uint64_t(timing >> 16) * 1'000'000, uint64_t(timing & 0xFFFF) * 1'000'000);
#ifndef OBS_CENSOR_TEST_BUILD
		const auto model = worker_.state();
		if (modelSettingsError_.load() || model != ModelState::ready) {
			clearSession();
			mask(modelSettingsError_.load() ? "Status.ModelError" : modelReason(model));
			return;
		}
		auto *device = static_cast<ID3D11Device *>(gs_get_device_obj());
		if (!device || FAILED(device->GetDeviceRemovedReason())) {
			clearSession();
			mask("Status.Graphics");
			return;
		}
		if (device != device_) {
			clearSession();
			device_ = device;
			context_.Reset();
			device->GetImmediateContext(context_.GetAddressOf());
		}
		if (!context_) {
			mask("Status.Graphics");
			return;
		}
#endif
		if (!lastTick_ || tick != lastTick_) {
			lastTick_ = tick;
			capture(parent, native, tick);
		}
		if (resetRequested_.load()) {
			clearSession();
			mask("Status.Warming");
			return;
		}
#ifndef OBS_CENSOR_TEST_BUILD
		worker_.consume([this](const Answer &answer) {
			if (answer.reused) {
				++reused_;
			} else {
				++completed_;
				inferenceNs_ += answer.inferenceNs;
			}
			const bool accepted = answer.decision == Decision::blocked
				? timeline_.detect(answer.frame, answer.hit)
				: timeline_.resolve(answer.frame.id, answer.decision, answer.completed);
			if (!accepted)
				++rejected_;
		});
#endif
		const auto selection = timeline_.select(tick, manualRequested());
#ifndef OBS_CENSOR_TEST_BUILD
		if (selection.reason == BlockReason::unavailable || selection.reason == BlockReason::awaiting ||
		    selection.reason == BlockReason::overloaded)
			++missing_;
		report(tick);
#endif
		if (!selection.frame) {
			mask(reasonText(selection.reason));
			return;
		}
		const auto &slot = ring_[selection.frame->slot];
		if (slot.id != selection.frame->id || !slot.target || resetRequested_.load()
#ifndef OBS_CENSOR_TEST_BUILD
		    || worker_.state() != ModelState::ready || modelSettingsError_.load()
#endif
		    ) {
			mask("Status.Graphics");
			return;
		}
		auto *texture = gs_texrender_get_texture(slot.target);
		const auto reason = manualRequested() ? BlockReason::manual : selection.reason;
		if (reason == BlockReason::clear) {
			if (drawTexture(texture, output, true))
				recordOutput("Status.Clear", actual, {}, false, selection.frame);
			else
				mask("Status.Graphics");
			return;
		}
		const auto intensity = reason == BlockReason::manual ? manualStrength(blurIntensity_.load()) : blurIntensity_.load();
		if (!intensity && selection.verified && reason != BlockReason::manual &&
		    drawTexture(texture, output, true)) {
			recordOutput("Status.ZeroBlur", actual, selection.detection, false, selection.frame);
			return;
		}
		const bool blurred = intensity > 0 && intensity < 100 && drawBlur(texture, output, intensity);
		if (!blurred)
			drawBlack(output);
		recordOutput(reasonText(reason), actual, selection.detection, blurred, selection.frame);
	}

private:
	bool manualRequested() const { return globalManual.load() || manual_.load(); }

	void releaseManualTarget()
	{
		if (manualTarget_) {
			gs_texrender_destroy(manualTarget_);
			manualTarget_ = nullptr;
		}
	}

	void renderManual(obs_source_t *parent, Size native, Size output)
	{
		const auto strength = manualStrength(blurIntensity_.load());
		bool blurred = false;
		if (strength > 0 && strength < 100 && native.width && native.height &&
		    gs_get_device_type() == GS_DEVICE_DIRECT3D_11 &&
		    obs_source_get_color_space(parent, 0, nullptr) == GS_CS_SRGB) {
			const auto pixels = native.width > maxWidth || native.height > maxHeight
				? fit(native, {maxWidth, maxHeight}) : native;
			if (beginTarget(manualTarget_, pixels, native)) {
				obs_source_video_render(parent);
				gs_texrender_end(manualTarget_);
				blurred = drawBlur(gs_texrender_get_texture(manualTarget_), output, strength);
			}
		}
		if (!blurred)
			drawBlack(output);
		recordOutput("Status.Manual", native, {}, blurred);
	}

	bool drawBlur(gs_texture_t *texture, Size output, int strength)
	{
		if (!blur_)
			blur_.emplace();
		return blur_->draw(texture, output, strength);
	}

	void updateStoredSettings()
	{
		auto *settings = obs_source_get_settings(source_);
		update(settings);
		obs_data_release(settings);
	}

	void recordOutput(const char *reason, Size size, Detection hit, bool blurred = false,
			  std::optional<Frame> frame = {})
	{
		const auto tick = obs_get_video_frame_time();
		std::lock_guard lock(statusMutex_);
		auto &state = history_;
		state.size = size;
		std::string_view key(reason);
#ifndef OBS_CENSOR_TEST_BUILD
		if (changing_ && (key == "Status.ModelLoading" || key == "Status.Warming")) {
			reason = "Status.Switch";
			key = reason;
		} else if (key != "Status.Manual" && key != "Status.Window") {
			changing_ = false;
		}
#endif
		const auto now = std::time(nullptr);
		const bool clear = key == "Status.Clear" || key == "Status.ManualLive";
		const int mode = clear ? 0 : blurred ? 1 : 2;
		if ((mode != loggedMode_ || key != loggedReason_) && tick >= nextTransitionLog_) {
			blog(LOG_INFO, "[BlurGuard] output=%s reason=%s capture_ms=%llu session=%llu frame=%llu",
			     mode == 0 ? "clear" : mode == 1 ? "blur" : "black", reason,
			     static_cast<unsigned long long>(frame ? frame->timestamp / 1'000'000 : 0),
			     static_cast<unsigned long long>(frame ? frame->id.session : 0),
			     static_cast<unsigned long long>(frame ? frame->id.sequence : 0));
			loggedMode_ = mode;
			loggedReason_ = reason;
			nextTransitionLog_ = tick + 500'000'000;
		}
		if (!state.changed || key != state.current || blurred != state.blurred) {
			state.current = reason;
			state.changed = now;
			state.blurred = blurred;
		}
		if (!clear) {
			state.last = reason;
			state.lastTime = now;
			state.lastBlurred = blurred;
		}
		state.partialLead = timeline_.partialLeadCount();
		if (tick == state.tick)
			return;
		state.tick = tick;
		if (key == "Status.Detected") {
			++state.detections;
			state.hit = hit;
			state.hitTime = now;
		} else if (key == "Status.Awaiting" || key == "Status.Unavailable" || key == "Status.Overloaded" ||
			   key == "Status.Stale" || key == "Status.Graphics" || key == "Status.ModelError" ||
			   key == "Status.ModelPath" || key == "Status.Source" || key == "Status.Window") {
			++state.failures;
		}
	}

	static void onCaptureChanged(void *data, calldata_t *) { static_cast<Filter *>(data)->invalidate(); }

	static void onEnabled(void *data, calldata_t *event)
	{
		auto &filter = *static_cast<Filter *>(data);
		filter.invalidate();
#ifndef OBS_CENSOR_TEST_BUILD
		if (calldata_bool(event, "enabled"))
			filter.updateAudio();
		else
			filter.audio_.restore(filter.source_);
#else
		(void)event;
#endif
	}

#ifndef OBS_CENSOR_TEST_BUILD
	void updateAudio()
	{
		if (suspended_.load() || operatingMode_.load() != OperatingMode::automatic)
			return;
		auto *settings = obs_source_get_settings(source_);
		audio_.update(source_, obs_data_get_string(settings, "audio_source"));
		obs_data_release(settings);
	}
#endif

	void registerHotkey(obs_source_t *parent)
	{
		// An OBS scene collection restores its filters as private sources.
		// Store the binding on the capture instead, keyed by the saved filter UUID.
		std::array<char, 80> name{};
		std::snprintf(name.data(), name.size(), "obs_censor.toggle.%s", obs_source_get_uuid(source_));
		hotkey_ = obs_hotkey_register_source(parent, name.data(), obs_module_text("Hotkey"),
			[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
				if (pressed)
					toggle(static_cast<Filter *>(data)->manual_);
			}, this);
	}

	void unregisterHotkey()
	{
		if (hotkey_ != OBS_INVALID_HOTKEY_ID) {
			obs_hotkey_unregister(hotkey_);
			hotkey_ = OBS_INVALID_HOTKEY_ID;
		}
	}

	static bool isWindow(obs_source_t *source)
	{
		const auto *id = obs_source_get_id(source);
		return id && std::strcmp(id, "window_capture") == 0;
	}

	static bool isCapture(obs_source_t *source)
	{
		const auto *id = obs_source_get_id(source);
		return isWindow(source) || (id && std::strcmp(id, "monitor_capture") == 0);
	}

	static bool isHooked(obs_source_t *source)
	{
		calldata_t data;
		std::array<uint8_t, 4096> storage;
		calldata_init_fixed(&data, storage.data(), storage.size());
		return proc_handler_call(obs_source_get_proc_handler(source), "get_hooked", &data) &&
		       calldata_bool(&data, "hooked");
	}

	void releaseTargets()
	{
		for (auto &slot : ring_) {
			if (slot.target)
				gs_texrender_destroy(slot.target);
			slot = {};
		}
#ifndef OBS_CENSOR_TEST_BUILD
		if (scaled_)
			gs_texrender_destroy(scaled_);
		scaled_ = nullptr;
		previous_.Reset();
		previousId_ = {};
		reportAt_ = captured_ = completed_ = dropped_ = rejected_ = inferenceNs_ = reused_ = missing_ = 0;
		for (auto &readback : readbacks_)
			readback = {};
#endif
	}

	void clearSession()
	{
		if (!lastTick_)
			return;
		lastTick_ = 0;
		timeline_.reset();
		releaseTargets();
#ifndef OBS_CENSOR_TEST_BUILD
		worker_.invalidate();
#endif
	}

	void releaseAutomaticGraphics()
	{
		clearSession();
#ifndef OBS_CENSOR_TEST_BUILD
		context_.Reset();
		device_ = nullptr;
#endif
	}

	void capture(obs_source_t *parent, Size native, uint64_t tick)
	{
		const auto frame = timeline_.push(tick);
		auto &slot = ring_[frame.slot];
		slot.id = {};
		const auto pixels = native.width > maxWidth || native.height > maxHeight
			? fit(native, {maxWidth, maxHeight}) : native;
		if (!beginTarget(slot.target, pixels, native)) {
			timeline_.resolve(frame.id, Decision::failed);
			return;
		}
		gs_blend_state_push();
		gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
		obs_source_video_render(parent);
		gs_blend_state_pop();
		gs_texrender_end(slot.target);
		slot.id = frame.id;

#ifdef OBS_CENSOR_TEST_BUILD
		const auto number = frame.id.sequence;
		const bool marked = number == 180 || (number >= 420 && number <= 449);
		timeline_.resolve(frame.id, marked ? Decision::blocked : Decision::clean, tick);
#else
		++captured_;
		pollReadbacks();
		if (!stage(frame, gs_texrender_get_texture(slot.target), native)) {
			++dropped_;
			timeline_.resolve(frame.id, Decision::failed);
		}
#endif
	}

#ifndef OBS_CENSOR_TEST_BUILD
	static const char *modelReason(ModelState state)
	{
		switch (state) {
		case ModelState::empty: return "Status.ModelPath";
		case ModelState::loading: return "Status.ModelLoading";
		case ModelState::ready: return "Ready";
		case ModelState::error: return "Status.ModelError";
		}
		return "Status.ModelError";
	}

	bool stage(Frame frame, gs_texture_t *texture, Size native)
	{
		auto entry = std::find_if(readbacks_.begin(), readbacks_.end(),
			[](const Readback &item) { return !item.frame; });
		const auto side = side_.load();
		const Size square{side, side};
		if (entry == readbacks_.end() || !beginTarget(scaled_, square, square, 0.0f))
			return false;
		const auto active = fit(native, square);
		gs_blend_state_push();
		gs_enable_blending(false);
		const bool drawn = drawTexture(texture, active, false);
		gs_blend_state_pop();
		gs_texrender_end(scaled_);
		if (!drawn)
			return false;

		auto *scaledTexture = gs_texrender_get_texture(scaled_);
		auto *source = scaledTexture ? static_cast<ID3D11Texture2D *>(gs_texture_get_obj(scaledTexture)) : nullptr;
		if (!source)
			return false;
		// Copy the full image before the scaled tensor. A ready tensor then
		// normally implies the earlier copy has completed on this context.
		if (native.width <= maxWidth && native.height <= maxHeight) {
			auto *full = static_cast<ID3D11Texture2D *>(gs_texture_get_obj(texture));
			if (!copyForReadback(full, entry->full))
				entry->full.Reset();
		}
		if (!copyForReadback(source, entry->texture))
			return false;
		entry->frame = frame;
		entry->active = active;
		return true;
	}

	bool copyForReadback(ID3D11Texture2D *source, ComPtr<ID3D11Texture2D> &target)
	{
		if (!source)
			return false;
		if (!target) {
			D3D11_TEXTURE2D_DESC desc{};
			source->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			if (FAILED(device_->CreateTexture2D(&desc, nullptr, target.GetAddressOf())))
				return false;
		}
		context_->CopyResource(target.Get(), source);
		return true;
	}

	bool matchesPrevious(Readback &item)
	{
		if (!item.full)
			return false;
		const auto id = item.frame->id;
		const bool adjacent = id.session == previousId_.session && id.sequence == previousId_.sequence + 1;
		previousId_ = id;
		previous_.Swap(item.full);
		if (!adjacent || !item.full)
			return false;

		D3D11_MAPPED_SUBRESOURCE current{}, prior{};
		if (FAILED(context_->Map(previous_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &current)))
			return false;
		bool same = false;
		if (SUCCEEDED(context_->Map(item.full.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &prior))) {
			same = identicalBgra(current.pData, current.RowPitch, prior.pData, prior.RowPitch,
					     nativeSize_.width, nativeSize_.height);
			context_->Unmap(item.full.Get(), 0);
		}
		context_->Unmap(previous_.Get(), 0);
		return same;
	}

	void pollReadbacks()
	{
		for (auto &item : readbacks_) {
			if (!item.frame)
				continue;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto result = context_->Map(item.texture.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT,
							  &mapped);
			if (result == DXGI_ERROR_WAS_STILL_DRAWING)
				continue;
			bool submitted = false;
			if (SUCCEEDED(result)) {
				if (mapped.pData && mapped.RowPitch >= item.active.width * 4)
					submitted = worker_.submit(*item.frame, item.active,
								   static_cast<const uint8_t *>(mapped.pData),
								   mapped.RowPitch, matchesPrevious(item));
				context_->Unmap(item.texture.Get(), 0);
			}
			if (!submitted) {
				++dropped_;
				timeline_.resolve(item.frame->id, SUCCEEDED(result) ? Decision::overloaded : Decision::failed);
			}
			item.frame.reset();
		}
	}

	void report(uint64_t tick)
	{
		constexpr uint64_t interval = 10'000'000'000;
		if (!reportAt_)
			reportAt_ = tick + interval;
		if (tick < reportAt_)
			return;
		const double meanMs = completed_ ? double(inferenceNs_) / double(completed_) / 1e6 : 0.0;
		blog(LOG_INFO, "[BlurGuard] 10 s: captured=%llu analyzed=%llu dropped=%llu late_or_old=%llu reused=%llu missing_output=%llu mean_inference=%.2f ms",
		     static_cast<unsigned long long>(captured_), static_cast<unsigned long long>(completed_),
		     static_cast<unsigned long long>(dropped_), static_cast<unsigned long long>(rejected_),
		     static_cast<unsigned long long>(reused_), static_cast<unsigned long long>(missing_), meanMs);
		reportAt_ = tick + interval;
		captured_ = completed_ = dropped_ = rejected_ = inferenceNs_ = reused_ = missing_ = 0;
	}
#endif

	obs_source_t *source_;
	obs_hotkey_id hotkey_{OBS_INVALID_HOTKEY_ID};
	std::atomic<bool> manual_{false};
	std::atomic<bool> resetRequested_{true};
	std::atomic<int> blurIntensity_{99};
	std::atomic<OperatingMode> operatingMode_{OperatingMode::automatic};
	std::atomic<bool> appliedGlobalPause_{false};
	std::atomic<bool> suspended_{false};
	std::atomic<bool> releaseAutomaticRequested_{false};
	std::atomic<uint64_t> lastRenderAt_{0};
	ResourceIdle resourceIdle_;
	gs_texrender_t *manualTarget_{};
	std::atomic<uint32_t> timingMs_{(1000u << 16) | 2000u};
	mutable std::mutex statusMutex_;
	OutputHistory history_{};
#ifndef OBS_CENSOR_TEST_BUILD
	bool configured_{};
	bool changing_{};
#endif
	std::atomic<uint32_t> lastWidth_{maxWidth};
	std::atomic<uint32_t> lastHeight_{maxHeight};
	Size nativeSize_{};
	uint64_t lastTick_{};
	uint64_t hookCheckAt_{};
	bool hooked_{};
	int loggedMode_{-1};
	std::string_view loggedReason_;
	uint64_t nextTransitionLog_{};
	std::optional<Blur> blur_{std::in_place};
	Timeline timeline_;
	std::array<TextureSlot, frameCapacity> ring_{};
#ifndef OBS_CENSOR_TEST_BUILD
	AudioSync audio_;
	AnalysisWorker worker_;
	std::atomic<bool> workerRestartPending_{false};
	std::atomic<uint32_t> side_{inputSize};
	ComPtr<ID3D11Texture2D> previous_;
	FrameId previousId_{};
	uint64_t reused_{};
	uint64_t missing_{};
	std::atomic<bool> modelSettingsError_{false};
	std::array<Readback, analysisCapacity> readbacks_{};
	ID3D11Device *device_{};
	ComPtr<ID3D11DeviceContext> context_;
	gs_texrender_t *scaled_{};
	uint64_t reportAt_{};
	uint64_t captured_{};
	uint64_t completed_{};
	uint64_t dropped_{};
	uint64_t rejected_{};
	uint64_t inferenceNs_{};
#endif
};

obs_properties_t *properties(void *data)
{
	auto *props = obs_properties_create();
#ifndef OBS_CENSOR_TEST_BUILD
	auto *operatingMode = obs_properties_add_list(props, "operating_mode", obs_module_text("OperatingMode"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(operatingMode, obs_module_text("Mode.Auto"), 0);
	obs_property_list_add_int(operatingMode, obs_module_text("Mode.Manual"), 1);
	auto *model = obs_properties_add_list(props, "model", obs_module_text("Model"),
					      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(model, obs_module_text("Fast"), 320);
	obs_property_list_add_int(model, obs_module_text("Detail"), 640);
	auto *blur = obs_properties_add_int_slider(props, "blur", obs_module_text("BlurStrength"), 0, 100, 1);
	obs_property_set_long_description(blur, obs_module_text("BlurHelp"));
	auto *warning = obs_properties_add_text(props, "zero_warning", obs_module_text("ZeroWarning"), OBS_TEXT_INFO);
	obs_property_set_visible(warning, false);
	obs_property_set_modified_callback(blur, [](obs_properties_t *p, obs_property_t *, obs_data_t *settings) {
		obs_property_set_visible(obs_properties_get(p, "zero_warning"), obs_data_get_int(settings, "blur") == 0);
		return true;
	});
#else
	obs_properties_add_text(props, "test_notice", obs_module_text("TestNotice"), OBS_TEXT_INFO);
#endif
	auto *filter = static_cast<Filter *>(data);
	const std::string state = filter ? filter->status() : obs_module_text("Status.Warming");
	obs_properties_add_text(props, "state", state.c_str(), OBS_TEXT_INFO);
	obs_properties_add_button2(props, "refresh", obs_module_text("Refresh"),
		[](obs_properties_t *p, obs_property_t *, void *context) {
			auto *instance = static_cast<Filter *>(context);
			if (!instance)
				return false;
			obs_property_set_description(obs_properties_get(p, "state"), instance->status().c_str());
			return true;
		}, nullptr);
#ifndef OBS_CENSOR_TEST_BUILD
	obs_properties_add_button2(props, "advanced_toggle", obs_module_text("AdvancedShow"),
		[](obs_properties_t *p, obs_property_t *button, void *) {
			auto *group = obs_properties_get(p, "advanced");
			const bool shown = !obs_property_visible(group);
			obs_property_set_visible(group, shown);
			obs_property_set_description(button, obs_module_text(shown ? "AdvancedHide" : "AdvancedShow"));
			return true;
		}, nullptr);
	auto *advanced = obs_properties_create();
	auto *audio = obs_properties_add_list(advanced, "audio_source", obs_module_text("FilmAudio"),
					       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(audio, obs_module_text("FilmAudioHelp"));
	obs_property_list_add_string(audio, obs_module_text("ManualAudio"), "");
	obs_property_list_add_string(audio, obs_module_text("CaptureAudio"), "capture");
	obs_enum_sources([](void *data, obs_source_t *src) {
		const auto *id = obs_source_get_id(src);
		if (id && std::strcmp(id, "wasapi_process_output_capture") == 0)
			obs_property_list_add_string(static_cast<obs_property_t *>(data), obs_source_get_name(src),
						     obs_source_get_uuid(src));
		return true;
	}, audio);
	auto *sensitivity = obs_properties_add_int_slider(advanced, "sensitivity",
							  obs_module_text("Sensitivity"), 0, 99, 1);
	obs_property_set_long_description(sensitivity, obs_module_text("SensitivityHelp"));
	obs_properties_add_int_slider(advanced, "hold_ms", obs_module_text("HoldMs"), 0, 10000, 100);
	auto *lead = obs_properties_add_int_slider(advanced, "lead_ms", obs_module_text("LeadMs"), 0, 2000, 100);
	obs_property_set_long_description(lead, obs_module_text("LeadHelp"));
	obs_properties_add_bool(advanced, "hide_male_breast", obs_module_text("HideMaleBreast"));
	obs_properties_add_path(advanced, "model_path_320", obs_module_text("FastPath"), OBS_PATH_FILE, "ONNX (*.onnx)", nullptr);
	obs_properties_add_path(advanced, "model_path", obs_module_text("ModelPath"), OBS_PATH_FILE, "ONNX (*.onnx)", nullptr);
	auto *group = obs_properties_add_group(props, "advanced", obs_module_text("Advanced"), OBS_GROUP_NORMAL, advanced);
	obs_property_set_visible(group, false);
#endif
	return props;
}

} // namespace

bool obs_module_load(void)
{
	globalManual = false;
	globalPause = false;
	const auto callback = [](void *state, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		if (pressed)
			toggle(*static_cast<std::atomic<bool> *>(state));
	};
	manualHotkey = obs_hotkey_register_frontend(manualHotkeyName, obs_module_text("Hotkey.GlobalManual"), callback,
						   &globalManual);
	pauseHotkey = obs_hotkey_register_frontend(pauseHotkeyName, obs_module_text("Hotkey.GlobalAnalysis"), callback,
						  &globalPause);
#ifndef OBS_CENSOR_TEST_BUILD
	connectFrontend();
#endif
	obs_source_info info{};
#ifdef OBS_CENSOR_TEST_BUILD
	info.id = "obs_censor_test_filter";
#else
	info.id = "obs_censor_filter";
	info.get_defaults = [](obs_data_t *settings) {
		obs_data_set_default_int(settings, "operating_mode", 0);
		obs_data_set_default_int(settings, "model", 320);
		obs_data_set_default_int(settings, "blur", 50);
		obs_data_set_default_int(settings, "sensitivity", 75);
		obs_data_set_default_int(settings, "hold_ms", 2000);
		obs_data_set_default_int(settings, "lead_ms", 1000);
		obs_data_set_default_bool(settings, "hide_male_breast", true);
	};
#endif
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
#ifdef OBS_CENSOR_TEST_BUILD
	info.get_name = [](void *) { return obs_module_text("TestFilterName"); };
#else
	info.get_name = [](void *) { return obs_module_text("FilterName"); };
#endif
	info.create = [](obs_data_t *settings, obs_source_t *source) -> void * {
		auto *filter = new (std::nothrow) Filter(source);
		if (filter)
			filter->initialize(settings);
		return filter;
	};
	info.destroy = [](void *data) { delete static_cast<Filter *>(data); };
	info.get_properties = properties;
	info.update = [](void *data, obs_data_t *settings) { static_cast<Filter *>(data)->update(settings); };
	info.filter_add = [](void *data, obs_source_t *parent) { static_cast<Filter *>(data)->connectParent(parent, true); };
	info.filter_remove = [](void *data, obs_source_t *parent) {
		static_cast<Filter *>(data)->connectParent(parent, false);
	};
	info.hide = [](void *data) { static_cast<Filter *>(data)->invalidate(); };
	info.video_tick = [](void *data, float) { static_cast<Filter *>(data)->tick(); };
	info.get_width = [](void *data) { return static_cast<Filter *>(data)->width(); };
	info.get_height = [](void *data) { return static_cast<Filter *>(data)->height(); };
	info.video_render = [](void *data, gs_effect_t *) { static_cast<Filter *>(data)->render(); };
	obs_register_source(&info);
	return true;
}

void obs_module_unload(void)
{
#ifndef OBS_CENSOR_TEST_BUILD
	if (removeFrontendCallback)
		removeFrontendCallback(onFrontendEvent, nullptr);
#endif
	if (manualHotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(manualHotkey);
	if (pauseHotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(pauseHotkey);
}
