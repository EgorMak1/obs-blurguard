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
#include "diagnostics.hpp"
#include "model-integrity.hpp"
#include "filter-defaults.hpp"
#include "shared-options.hpp"
#include "status-dock.hpp"
#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <condition_variable>
#include <thread>
#include <vector>
#endif

#ifdef BG_NV12_BUFFER
#include "nv12-buffer.hpp"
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
constexpr const char *filterId = "obs_censor_filter";
constexpr const char *manualHotkeyName = "BlurGuard.GlobalManual";
constexpr const char *pauseHotkeyName = "BlurGuard.GlobalAnalysis";
obs_hotkey_id manualHotkey = OBS_INVALID_HOTKEY_ID;
obs_hotkey_id pauseHotkey = OBS_INVALID_HOTKEY_ID;

#ifndef OBS_CENSOR_TEST_BUILD
Diagnostics diagnostics;
decltype(&obs_frontend_get_profile_config) frontendConfig{};
decltype(&obs_frontend_remove_event_callback) removeFrontendCallback{};
decltype(&obs_frontend_get_main_window_handle) frontendWindow{};
std::mutex legacyBindingMutex;
obs_data_array_t *legacyBinding{};
bool profileReady{};
enum class SharedPhase { local, loading, ready, failed };
std::atomic<SharedPhase> sharedPhase{SharedPhase::local};
std::atomic<uint64_t> sharedRevision{};
std::mutex optionsMutex;
std::optional<SharedOptions> sharedOptions;
std::string optionsFile;
std::atomic<uint64_t> saveAfter{};
std::atomic<bool> saveQueued{};
std::optional<SharedOptions> lastSavedOptions;
bool lastSavedManual{};
bool frontendReady{};
decltype(&obs_frontend_remove_save_callback) removeSaveCallback{};
void prepareSharedOptions();

void requestOptionsSave()
{
	saveAfter = os_gettime_ns() + 200'000'000;
}

void saveOptions(obs_data_t *, bool saving, void *)
{
	if (!saving || sharedPhase.load() != SharedPhase::ready)
		return;
	SharedOptions current;
	{
		std::lock_guard lock(optionsMutex);
		if (!sharedOptions)
			return;
		current = *sharedOptions;
	}
	current.value[SharedOptions::mode] = globalPause.load();
	const auto manual = globalManual.load();
	if (lastSavedOptions == current && lastSavedManual == manual)
		return;
	auto data = newSettings();
	current.write(data.get());
	obs_data_set_int(data.get(), "schema", 1);
	obs_data_set_bool(data.get(), "manual_blur", manual);
	if (!obs_data_save_json_safe(data.get(), optionsFile.c_str(), "tmp", "bak"))
		blog(LOG_ERROR, "[BlurGuard] Unable to save shared settings. Check the plugin configuration folder.");
	else {
		lastSavedOptions = current;
		lastSavedManual = manual;
	}
}

void flushOptionsIfDue(uint64_t now)
{
	auto deadline = saveAfter.load();
	if (!deadline || deadline > now || saveQueued.load() || !saveAfter.compare_exchange_strong(deadline, 0))
		return;
	saveQueued = true;
	obs_queue_task(OBS_TASK_UI, [](void *) {
		saveOptions(nullptr, true, nullptr);
		saveQueued = false;
	}, nullptr, false);
}
obs_output_t *hotkeyGroup{};
thread_local bool loadingBindings{};

void saveBinding(config_t *config, const char *name, obs_data_array_t *bindings)
{
	auto *data = obs_data_create();
	obs_data_set_array(data, "bindings", bindings);
	config_set_string(config, "Hotkeys", name, obs_data_get_json(data));
	if (config_save_safe(config, "tmp", nullptr) != CONFIG_SUCCESS)
		blog(LOG_WARNING, "[BlurGuard] Could not save shortcut %s", name);
	obs_data_release(data);
}

void onBindingChanged(void *, calldata_t *event)
{
	if (loadingBindings)
		return;
	auto *hotkey = static_cast<obs_hotkey_t *>(calldata_ptr(event, "key"));
	if (!hotkey)
		return;
	const auto id = obs_hotkey_get_id(hotkey);
	if (id != manualHotkey && id != pauseHotkey)
		return;
	if (auto *profile = frontendConfig()) {
		auto *bindings = obs_hotkey_save(id);
		saveBinding(profile, obs_hotkey_get_name(hotkey), bindings);
		obs_data_array_release(bindings);
	}
}

void migrateLegacyBinding(config_t *config)
{
	if (!legacyBinding || !config)
		return;
	// A binding explicitly set in the current profile takes precedence.
	if (!config_has_user_value(config, "Hotkeys", manualHotkeyName)) {
		saveBinding(config, manualHotkeyName, legacyBinding);
		loadingBindings = true;
		obs_hotkey_load(manualHotkey, legacyBinding);
		loadingBindings = false;
	}
	obs_data_array_release(legacyBinding);
	legacyBinding = nullptr;
}

void setDialogText(HWND dialog, int id, const char *key)
{
	const auto *text = obs_module_text(key);
	const int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
	if (length <= 0)
		return;
	std::wstring wide(length, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text, -1, wide.data(), length);
	if (id)
		SetDlgItemTextW(dialog, id, wide.c_str());
	else
		SetWindowTextW(dialog, wide.c_str());
}

INT_PTR CALLBACK controlsDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM)
{
	switch (message) {
	case WM_INITDIALOG:
		setDialogText(dialog, 0, "Controls.Title");
		setDialogText(dialog, 101, "Controls.Manual");
		setDialogText(dialog, 102, "Controls.Pause");
		setDialogText(dialog, 103, "Controls.Help");
		setDialogText(dialog, IDCANCEL, "Controls.Close");
		CheckDlgButton(dialog, 101, globalManual.load() ? BST_CHECKED : BST_UNCHECKED);
		CheckDlgButton(dialog, 102, globalPause.load() ? BST_CHECKED : BST_UNCHECKED);
		return TRUE;
	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case 101: globalManual = IsDlgButtonChecked(dialog, 101) == BST_CHECKED; requestOptionsSave(); return TRUE;
		case 102: globalPause = IsDlgButtonChecked(dialog, 102) == BST_CHECKED; requestOptionsSave(); return TRUE;
		case IDCANCEL: EndDialog(dialog, 0); return TRUE;
		}
		break;
	case WM_CLOSE:
		EndDialog(dialog, 0);
		return TRUE;
	}
	return FALSE;
}

void showControls(void *)
{
	HMODULE module{};
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			       reinterpret_cast<LPCWSTR>(&controlsDialog), &module))
		DialogBoxParamW(module, MAKEINTRESOURCEW(201), frontendWindow ? static_cast<HWND>(frontendWindow()) : nullptr,
				controlsDialog, 0);
}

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
	if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING || event == OBS_FRONTEND_EVENT_EXIT) {
		saveOptions(nullptr, true, nullptr);
		sharedPhase = SharedPhase::loading;
	}
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING ||
	    (frontendReady && event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED)) {
		frontendReady = true;
		prepareSharedOptions();
	}
	if (event == OBS_FRONTEND_EVENT_EXIT) {
		destroyStatusDock();
		return;
	}
	if (event != OBS_FRONTEND_EVENT_FINISHED_LOADING && event != OBS_FRONTEND_EVENT_PROFILE_CHANGED)
		return;
	if (auto *profile = frontendConfig()) {
		std::lock_guard lock(legacyBindingMutex);
		profileReady = true;
		loadingBindings = true;
		loadGlobalBinding(profile, manualHotkey, manualHotkeyName);
		loadGlobalBinding(profile, pauseHotkey, pauseHotkeyName);
		loadingBindings = false;
		migrateLegacyBinding(profile);
	}
}

void createHotkeyGroup()
{
	// OBS groups output-owned shortcuts by name. This owner has no media and cannot start.
	obs_output_info info{};
	info.id = "blurguard_hotkeys";
	info.get_name = [](void *) { return "BlurGuard"; };
	info.create = [](obs_data_t *, obs_output_t *output) -> void * { return output; };
	info.destroy = [](void *) {};
	info.start = [](void *) { return false; };
	info.stop = [](void *, uint64_t) {};
	obs_register_output(&info);
	hotkeyGroup = obs_output_create(info.id, "BlurGuard", nullptr, nullptr);
}

void connectFrontend(HMODULE library)
{
	if (!library)
		return;
	frontendConfig = reinterpret_cast<decltype(frontendConfig)>(GetProcAddress(library, "obs_frontend_get_profile_config"));
	frontendWindow = reinterpret_cast<decltype(frontendWindow)>(GetProcAddress(library, "obs_frontend_get_main_window_handle"));
	const auto menu = reinterpret_cast<decltype(&obs_frontend_add_tools_menu_item)>(
		GetProcAddress(library, "obs_frontend_add_tools_menu_item"));
	const auto add = reinterpret_cast<decltype(&obs_frontend_add_event_callback)>(
		GetProcAddress(library, "obs_frontend_add_event_callback"));
	const auto remove = reinterpret_cast<decltype(removeFrontendCallback)>(
		GetProcAddress(library, "obs_frontend_remove_event_callback"));
	if (frontendConfig && add && remove) {
		const auto addSave = reinterpret_cast<decltype(&obs_frontend_add_save_callback)>(
			GetProcAddress(library, "obs_frontend_add_save_callback"));
		removeSaveCallback = reinterpret_cast<decltype(removeSaveCallback)>(
			GetProcAddress(library, "obs_frontend_remove_save_callback"));
		if (addSave && removeSaveCallback)
			addSave(saveOptions, nullptr);
		sharedPhase = SharedPhase::loading;
		add(onFrontendEvent, nullptr);
		removeFrontendCallback = remove;
		if (hotkeyGroup)
			signal_handler_connect(obs_get_signal_handler(), "hotkey_bindings_changed", onBindingChanged, nullptr);
	}
	if (menu)
		menu(obs_module_text("Controls.Title"), showControls, nullptr);
}
#endif
constexpr uint32_t maxWidth = 1920;
constexpr uint32_t maxHeight = 1080;
constexpr uint64_t sessionGap = 250'000'000;
#ifndef OBS_CENSOR_TEST_BUILD
constexpr long long settingsVersion = 1;
#endif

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

	bool available()
	{
		return load() && gs_effect_get_technique(effect_, "Downsample") &&
			gs_effect_get_technique(effect_, "Gaussian");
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

std::string selectedModelPath(obs_data_t *settings, bool fast)
{
	std::string path = obs_data_get_string(settings, fast ? "model_path_320" : "model_path");
	if (path.empty()) {
		std::unique_ptr<char, decltype(&bfree)> installed(
			obs_module_file(fast ? "models/320n.onnx" : "models/640m.onnx"), bfree);
		if (installed)
			path = installed.get();
	}
	return path;
}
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
	explicit AnalysisWorker(std::uint64_t source) : source_(source) {}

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
		queueDepth_ = 0;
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
		queueDepth_ = 0;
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

	std::pair<ModelState, Detector::GraphAssignment> checkState()
	{
		std::lock_guard lock(mutex_);
		const auto state = state_.load();
		return {state, state == ModelState::ready ? graph_ : Detector::GraphAssignment{}};
	}
	std::size_t queueDepth() const { return queueDepth_.load(std::memory_order_relaxed); }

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
		queueDepth_.store(queued_, std::memory_order_relaxed);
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
	void publish(DiagnosticKind kind, Frame frame = {}, std::uint64_t value = 0, std::uint64_t detail = 0) const
	{
		diagnostics.push({os_gettime_ns(), source_, kind, frame, value, detail});
	}

	void run() noexcept
	{
		try {
			runLoop();
		} catch (const std::exception &error) {
			blog(LOG_ERROR, "[BlurGuard] Analysis worker stopped: %s", error.what());
			publish(DiagnosticKind::error);
			state_ = ModelState::error;
		}
		{
			std::lock_guard lock(mutex_);
			queued_ = available_ = 0;
			queueDepth_ = 0;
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
		Frame lastDetected{};
		const auto endDetection = [&](Frame frame = {}) {
			if (lastDetected.id.sequence)
				publish(DiagnosticKind::detectionEnd, frame.id.sequence ? frame : lastDetected);
			lastDetected = {};
		};
		for (;;) {
			std::unique_lock lock(mutex_);
			wake_.wait(lock, [&] { return stopping_ || modelVersion_ != activeVersion || queued_; });
			if (stopping_) {
				lock.unlock();
				endDetection();
				if (detector) {
					detector.reset();
					publish(DiagnosticKind::modelUnloaded, {}, Detector::side(model));
				}
				return;
			}
			if (modelVersion_ != activeVersion) {
				activeVersion = modelVersion_;
				const auto path = path_;
				const auto previousModel = model;
				model = model_;
				previous = {};
				cached = Decision::pending;
				cachedHit = {};
				const char *name = model == Model::fast ? "320n" : "640m";
				lock.unlock();
				endDetection();
				if (detector) {
					detector.reset();
					publish(DiagnosticKind::modelUnloaded, {}, Detector::side(previousModel));
				}
				ModelState next = ModelState::empty;
				Detector::GraphAssignment graph;
				if (!path.empty()) {
					publish(DiagnosticKind::modelLoading, {}, Detector::side(model));
					try {
						const std::u8string utf8(path.begin(), path.end());
						const std::filesystem::path weights(utf8);
						verifyModel(weights, model == Model::fast);
						detector = std::make_unique<Detector>(weights, model);
						graph = detector->graphAssignment();
						blog(LOG_INFO, "[BlurGuard] %s loaded, DirectML nodes: %zu, other nodes: %zu", name,
						     graph.directmlNodes, graph.otherNodes);
						next = ModelState::ready;
						publish(DiagnosticKind::modelLoaded, {}, Detector::side(model));
					} catch (const std::exception &error) {
						blog(LOG_ERROR, "[BlurGuard] %s could not load: %s", name, error.what());
						next = ModelState::error;
						publish(DiagnosticKind::error, {}, Detector::side(model));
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
					graph_ = graph;
					state_ = next;
				}
				continue;
			}

			std::swap(job, jobs_[jobStart_]);
			const float threshold = (100 - sensitivity_) / 100.0f;
			const bool hideMaleBreast = hideMaleBreast_;
			jobStart_ = (jobStart_ + 1) % jobs_.size();
			--queued_;
			queueDepth_.store(queued_, std::memory_order_relaxed);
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
					const bool prepared = prepareInput(job, input, Detector::side(model));
					const auto inferenceStart = os_gettime_ns();
					publish(DiagnosticKind::prepare, job.frame, inferenceStart - began);
					if (prepared) {
						decision = detector->classify(input.data(), &cachedHit, threshold, hideMaleBreast);
						publish(DiagnosticKind::analysisTime, job.frame, os_gettime_ns() - inferenceStart);
					}
				}
			} catch (const std::exception &error) {
				blog(LOG_WARNING, "[BlurGuard] Inference failed: %s", error.what());
			}
			const auto ended = os_gettime_ns();
			if (ended >= job.frame.timestamp)
				publish(DiagnosticKind::waiting, job.frame, ended - job.frame.timestamp);
			publish(DiagnosticKind::result, job.frame, static_cast<unsigned>(decision), reuse);
			if (lastDetected.id.sequence && lastDetected.id.session != id.session)
				endDetection();
			if (decision == Decision::blocked) {
				if (!lastDetected.id.sequence)
					publish(DiagnosticKind::detectionBegin, job.frame);
				lastDetected = job.frame;
			} else {
				endDetection(job.frame);
			}
			if (decision == Decision::failed)
				publish(DiagnosticKind::error, job.frame);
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
	const std::uint64_t source_;
	std::atomic<std::size_t> queueDepth_{};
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
	bool hideMaleBreast_{Detector::hideMaleByDefault};
	uint64_t modelVersion_{};
	std::atomic<uint64_t> captureEpoch_{};
	std::atomic<ModelState> state_{ModelState::empty};
	Detector::GraphAssignment graph_{};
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
#ifdef BG_NV12_BUFFER
	Nv12Frame nv12;
	bool available() const { return target || nv12; }
#else
	bool available() const { return target != nullptr; }
#endif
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
#ifndef OBS_CENSOR_TEST_BUILD
	LoadWarning load;
#endif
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
	bool delayedFrame{};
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
		diagnostics.releaseSource(diagnosticSource_);
#endif
		unregisterHotkey();
		obs_enter_graphics();
		releaseTargets();
#ifdef BG_NV12_BUFFER
		nv12Buffer_.reset();
#endif
		gs_texrender_destroy(manualTarget_);
		blur_.reset();
		obs_leave_graphics();
	}

	void initialize(obs_data_t *settings)
	{
		signal_handler_connect(obs_source_get_signal_handler(source_), "enable", onEnabled, this);
#ifndef OBS_CENSOR_TEST_BUILD
		// Defer the first model load until OBS actually uses this capture.
		suspended_ = sharedPhase.load() != SharedPhase::local;
#endif
		update(settings);
	}

#ifndef OBS_CENSOR_TEST_BUILD
	ProtectionStatus dockStatus(bool active) const
	{
		std::lock_guard lock(statusMutex_);
		const auto now = os_gettime_ns();
		const auto rendered = lastRenderAt_.load();
		const bool recent = rendered && now >= rendered && now - rendered < 1'000'000'000;
		const bool transitioning = operatingMode_.load() == OperatingMode::switching ||
			appliedGlobalPause_.load() != globalPause.load();
		const char *reason = (recent && !transitioning && history_.tick) ? history_.current : "Status.Warming";
		const bool zero = operatingMode_.load() == OperatingMode::automatic && blurIntensity_.load() == 0;
		return protectionStatus(obs_source_enabled(source_), active, zero, reason, history_.blurred,
					history_.load.active());
	}

	ProtectionCheck inspectProtection()
	{
		ProtectionCheck check;
		const auto enabled = obs_source_enabled(source_);
		auto *parent = obs_filter_get_parent(source_);
		const auto active = parent && obs_source_active(parent);
		const auto mode = operatingMode_.load();
		OutputHistory output;
		{
			std::lock_guard lock(statusMutex_);
			output = history_;
		}
		const auto now = os_gettime_ns();
		const auto rendered = lastRenderAt_.load();
		const bool recent = enabled && active && rendered && now >= rendered && now - rendered < sessionGap * 4 &&
			output.tick && !resetRequested_.load() && !suspended_.load() &&
			appliedGlobalPause_.load() == globalPause.load();
		const auto [workerState, graph] = worker_.checkState();
		const auto modelState = modelSettingsError_.load() ? ModelState::error : workerState;

		auto *settings = obs_source_get_settings(source_);
		check.fast = obs_data_get_int(settings, "model") == 320;
		const auto path = selectedModelPath(settings, check.fast);
		if (!path.empty())
			check.modelPath = std::filesystem::path(std::u8string(path.begin(), path.end()));
		const auto *selection = obs_data_get_string(settings, "audio_source");
		const bool audioSelected = *selection;
		const auto offset = AudioSync::inspectOffset(source_, selection);
		obs_data_release(settings);

		// Validate the shader in the existing graphics context without drawing to the scene.
		bool effectAvailable = false;
		obs_video_info video{};
		if (obs_get_video_info(&video)) {
			obs_enter_graphics();
			{
				Blur probe;
				effectAvailable = gs_get_device_type() == GS_DEVICE_DIRECT3D_11 && probe.available();
			}
			obs_leave_graphics();
		}
		const auto add = [&](const char *label, const std::string &value) {
			check.details += obs_module_text(label);
			check.details += value;
			check.details += '\n';
		};
		add("Check.Filter", obs_module_text(!enabled ? "Dock.Disabled" : !active ? "Dock.Inactive" :
			mode == OperatingMode::manual ? "Mode.Manual" : mode == OperatingMode::automatic
			? "Mode.Auto" : "Session.ModeSwitch"));
		add("Check.Detector", obs_module_text(mode == OperatingMode::manual ? "Check.NotUsed" : modelReason(modelState)));
		if (modelState == ModelState::ready && graph.directmlNodes > 0) {
			add("Check.Provider", "DirectML · " + std::to_string(graph.directmlNodes) +
				" / " + std::to_string(graph.directmlNodes + graph.otherNodes) + obs_module_text("Check.Nodes"));
		} else {
			add("Check.Provider", obs_module_text("Check.Unknown"));
		}
		add("Check.Effect", obs_module_text(effectAvailable ? "Check.EffectReady" : "Check.EffectUnavailable"));
		add("Check.Buffer", obs_module_text(mode == OperatingMode::manual ? "Check.NotUsed" :
			recent && output.delayedFrame ? "Check.BufferReady" : "Check.BufferPending"));
		add("Check.AudioSource", obs_module_text(offset ? "Check.AudioLinked" :
			audioSelected ? "Check.AudioMissing" : "Session.AudioNone"));
		add("Session.Audio", offset ? std::to_string(*offset / 1'000'000) + obs_module_text("Session.Milliseconds")
					   : obs_module_text("Check.Unknown"));
		add("Check.Output", obs_module_text(recent ? output.current : "NoOutput"));
		return check;
	}

	void resetFilter()
	{
		auto *current = obs_source_get_settings(source_);
		auto *replacement = copyWithDefaultFilterSettings(current);
		obs_data_release(current);
		invalidate();
		obs_source_reset_settings(source_, replacement);
		obs_data_release(replacement);
		obs_source_update_properties(source_);
	}

	std::string sessionDetails() const
	{
		const auto sample = diagnostics.session(diagnosticSource_);
		if (!sample)
			return {};
		const auto mode = operatingMode_.load();
		const bool enabled = obs_source_enabled(source_);
		const auto *modeText = !enabled || suspended_.load() ? "Session.ModeOff"
			: mode == OperatingMode::automatic ? "Mode.Auto"
			: mode == OperatingMode::manual ? "Mode.Manual" : "Session.ModeSwitch";
		const char *audio = "Session.AudioOff";
		if (enabled && !suspended_.load() && mode == OperatingMode::automatic) {
			auto *settings = obs_source_get_settings(source_);
			const bool selected = *obs_data_get_string(settings, "audio_source");
			obs_data_release(settings);
			audio = "Session.AudioNone";
			if (selected) {
				switch (audio_.status()) {
				case AudioSync::Status::applied: audio = "Session.AudioApplied"; break;
				case AudioSync::Status::waiting: audio = "Session.AudioWaiting"; break;
				case AudioSync::Status::unavailable: audio = "Session.AudioUnavailable"; break;
				}
			}
		}

		std::string text;
		const auto field = [&](const char *name, const std::string &value) {
			text += obs_module_text(name);
			text += value;
			text += '\n';
		};
		const auto formatted = [](const char *format, double value) {
			char buffer[48]{};
			std::snprintf(buffer, sizeof(buffer), format, value);
			return std::string(buffer);
		};
		field("Session.Runtime", formatted("%.1f", double(sample->elapsedNs) / 1e9) + obs_module_text("Session.Seconds"));
		field("Session.Mode", obs_module_text(modeText));
		field("Session.Rate", formatted("%.1f", sample->analysesPerSecond) + obs_module_text("Session.PerSecond"));
		field("Session.Analysis", sample->analyzed
			? formatted("%.2f", sample->meanAnalysisMs) + obs_module_text("Session.Milliseconds") : "—");
		field("Session.Episodes", std::to_string(sample->episodes));
		field("Session.Frames", std::to_string(sample->positiveFrames));
		field("Session.Blur", formatted("%.1f", double(sample->blurredNs) / 1e9) + obs_module_text("Session.Seconds"));
		field("Session.Skipped", std::to_string(sample->skipped));
		field("Session.Emergency", std::to_string(sample->emergency));
		field("Session.Audio", obs_module_text(audio));
		field("Session.Lost", std::to_string(sample->lost));
		return text;
	}

	void load(obs_data_t *settings)
	{
		restored_ = true;
		if (!obs_data_has_user_value(settings, "blurguard_settings_version") &&
		    !obs_data_has_user_value(settings, "sensitivity")) {
			obs_data_set_int(settings, "sensitivity", 75);
			update(settings);
		}
		// During filter_add the linked application may not have been loaded yet.
		updateAudio();
	}

	bool restored() const { return restored_.load(); }
	obs_data_t *savedSettings() const { return obs_source_get_settings(source_); }

	bool needsModelFile() const
	{
		const auto state = worker_.state();
		return modelSettingsError_.load() || state == ModelState::empty || state == ModelState::error;
	}
#endif

	void update(obs_data_t *settings, bool edit = false)
	{
#ifndef OBS_CENSOR_TEST_BUILD
		const auto phase = sharedPhase.load();
		if (phase == SharedPhase::loading || phase == SharedPhase::failed)
			return;
		if (phase == SharedPhase::ready) {
			const auto incoming = SharedOptions::read(settings);
			SharedOptions effective;
			{
				std::lock_guard lock(optionsMutex);
				if (!sharedOptions && incoming) {
					sharedOptions = *incoming;
					globalPause = incoming->value[SharedOptions::mode] != 0;
					++sharedRevision;
					requestOptionsSave();
				}
				if (!sharedOptions)
					return;
				effective = *sharedOptions;
				effective.value[SharedOptions::mode] = globalPause.load();
				if (edit && incoming && lastOptions_) {
					effective.merge(*lastOptions_, *incoming);
					if (lastOptions_->value[SharedOptions::mode] != incoming->value[SharedOptions::mode])
						globalPause = effective.value[SharedOptions::mode] != 0;
				}
				if (*sharedOptions != effective) {
					sharedOptions = effective;
					++sharedRevision;
					requestOptionsSave();
				}
				lastOptions_ = effective;
				optionsRevision_ = sharedRevision.load();
			}
			if (incoming != effective || !obs_data_get_bool(settings, "blurguard_shared_v1")) {
				effective.write(settings);
				obs_data_set_bool(settings, "blurguard_shared_v1", true);
				if (obs_filter_get_parent(source_))
					obs_source_update_properties(source_);
			}
		}
#else
		(void)edit;
#endif
		const bool paused = globalPause.load();
		appliedGlobalPause_ = paused;
		bool savedManual = obs_data_get_int(settings, "operating_mode") == 1;
#ifndef OBS_CENSOR_TEST_BUILD
		if (phase == SharedPhase::ready)
			savedManual = false; // The checkbox is authoritative, even on a formerly manual source.
#endif
		const auto requested = wantsManualMode(savedManual, paused)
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
			const auto path = runAutomatic ? selectedModelPath(settings, fast) : std::string{};
			const auto sensitivity = static_cast<int>(std::clamp(obs_data_get_int(settings, "sensitivity"), 0ll, 99ll));
			diagnosticOptions_ = static_cast<unsigned>(sensitivity) |
				(unsigned(obs_data_get_bool(settings, "hide_male_breast")) << 8) | ((fast ? 320u : 640u) << 16);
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
#ifndef OBS_CENSOR_TEST_BUILD
		const auto phase = sharedPhase.load();
		if (phase == SharedPhase::loading || phase == SharedPhase::failed)
			return;
		if (phase == SharedPhase::ready)
			flushOptionsIfDue(now);
		if (phase == SharedPhase::ready && (optionsRevision_.load() != sharedRevision.load() ||
						    appliedGlobalPause_.load() != globalPause.load())) {
			if (!inUse && !suspended_.exchange(true)) {
				resetRequested_ = true;
				releaseAutomaticRequested_ = true;
			}
			updateStoredSettings();
		}
		if (enabled && inUse && now >= diagnosticHeartbeat_) {
			diagnosticHeartbeat_ = now + 500'000'000;
			const auto modelState = modelSettingsError_.load() ? ModelState::error : worker_.state();
			const auto model = modelState == ModelState::empty ? 0u : side_.load();
			const auto options = std::uint64_t(diagnosticOptions_.load()) |
				(std::uint64_t(blurIntensity_.load()) << 32) | (std::uint64_t(operatingMode_.load()) << 40);
			publish(DiagnosticKind::settings, {}, options, timingMs_.load());
			if (const auto format = diagnosticBuffer_.load())
				publish(DiagnosticKind::bufferFormat, {}, format);
			publish(DiagnosticKind::active, {}, worker_.queueDepth(), model * 4 + static_cast<unsigned>(modelState));
		}
#endif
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
			drawBlack(output);
			recordOutput(status, actual, {});
		};
#ifndef OBS_CENSOR_TEST_BUILD
		const auto phase = sharedPhase.load();
		if (phase == SharedPhase::loading || phase == SharedPhase::failed ||
		    (phase == SharedPhase::ready && optionsRevision_.load() != sharedRevision.load())) {
			mask(phase == SharedPhase::failed ? "Status.SettingsError" : "Status.Warming");
			return;
		}
#endif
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
#ifndef OBS_CENSOR_TEST_BUILD
		if (mode != diagnosticMode_) {
			diagnosticMode_ = mode;
			publish(DiagnosticKind::mode, {}, static_cast<unsigned>(mode));
		}
		const bool manual = manualRequested();
		if (manual != diagnosticManual_) {
			diagnosticManual_ = manual;
			publish(manual ? DiagnosticKind::manualOn : DiagnosticKind::manualOff);
		}
#endif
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
#ifdef BG_NV12_BUFFER
			if (invalidated || native != nativeSize_)
				nv12Fallback_ = false;
#endif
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
#ifdef BG_NV12_BUFFER
			nv12Fallback_ = false;
#endif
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
		if (slot.id != selection.frame->id || !slot.available() || resetRequested_.load()
#ifndef OBS_CENSOR_TEST_BUILD
		    || worker_.state() != ModelState::ready || modelSettingsError_.load()
#endif
		    ) {
			mask("Status.Graphics");
			return;
		}
#ifdef BG_NV12_BUFFER
		auto *texture = slot.nv12 ? nv12Buffer_->decode(slot.nv12) : gs_texrender_get_texture(slot.target);
		if (!texture) {
			fallbackToBgra();
			mask("Status.Graphics");
			return;
		}
#else
		auto *texture = gs_texrender_get_texture(slot.target);
#endif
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
		const bool blurred = intensity > 0 && intensity < 100 && drawMeasuredBlur(texture, output, intensity,
											 *selection.frame);
		if (!blurred)
			drawBlack(output);
		recordOutput(reasonText(reason), actual, selection.detection, blurred, selection.frame);
	}

private:
#ifndef OBS_CENSOR_TEST_BUILD
	void publish(DiagnosticKind kind, Frame frame = {}, std::uint64_t value = 0, std::uint64_t detail = 0) const
	{
		diagnostics.push({os_gettime_ns(), diagnosticSource_, kind, frame, value, detail});
	}

	void recordDiagnosticOutput(std::string_view reason, Size size, bool blurred, std::optional<Frame> frame)
	{
		const auto correlated = frame.value_or(Frame{});
		if (size.width && size.height && size != diagnosticSize_) {
			diagnosticSize_ = size;
			publish(DiagnosticKind::size, correlated, size.width, size.height);
		}
		const bool lost = reason == "Status.Source" || reason == "Status.Window";
		if (lost != diagnosticSourceLost_) {
			diagnosticSourceLost_ = lost;
			publish(lost ? DiagnosticKind::sourceLost : DiagnosticKind::sourceRestored, correlated);
		}
		if (blurred != diagnosticBlurred_) {
			diagnosticBlurred_ = blurred;
			publish(blurred ? DiagnosticKind::blurBegin : DiagnosticKind::blurEnd, correlated);
		}
		const bool awaiting = reason == "Status.Awaiting";
		const bool overload = reason == "Status.Overloaded";
		const bool error = reason == "Status.Unavailable" || reason == "Status.Stale" ||
				   reason == "Status.Graphics" || reason == "Status.ModelError";
		if (awaiting || overload || error || lost || reason == "Status.ModelPath")
			publish(DiagnosticKind::emergency, correlated);
		if (awaiting)
			publish(DiagnosticKind::deadline, correlated);
		if (reason != diagnosticReason_ && (overload || error))
			publish(overload ? DiagnosticKind::overload : DiagnosticKind::error, correlated);
		diagnosticReason_ = reason;

		const bool clear = reason == "Status.Clear" || reason == "Status.ManualLive";
		const auto presentation = clear ? 0u : blurred ? 1u : reason == "Status.ZeroBlur" ? 3u : 2u;
		publish(DiagnosticKind::output, correlated, presentation);
	}
#endif

	bool manualRequested() const
	{
		return manual_.load() || globalManual.load();
	}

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
				blurred = drawMeasuredBlur(gs_texrender_get_texture(manualTarget_), output, strength);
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

	bool drawMeasuredBlur(gs_texture_t *texture, Size output, int strength, [[maybe_unused]] Frame frame = {})
	{
#ifndef OBS_CENSOR_TEST_BUILD
		const auto start = os_gettime_ns();
#endif
		const bool blurred = drawBlur(texture, output, strength);
#ifndef OBS_CENSOR_TEST_BUILD
		publish(DiagnosticKind::blurTime, frame, os_gettime_ns() - start);
#endif
		return blurred;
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
		state.delayedFrame = frame.has_value();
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
#ifndef OBS_CENSOR_TEST_BUILD
		const auto id = frame ? frame->id : FrameId{};
		state.load.observe(tick, id.session, id.sequence, worker_.queueDepth(),
				   key == "Status.Awaiting" || key == "Status.Overloaded");
		recordDiagnosticOutput(key, size, blurred, frame);
#endif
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
#ifdef OBS_CENSOR_TEST_BUILD
		hotkey_ = obs_hotkey_register_source(parent, name.data(), obs_module_text("Hotkey"),
			[](void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
				if (pressed)
					toggle(static_cast<Filter *>(data)->manual_);
			}, this);
#else
		// Read the old saved binding through OBS, then discard the temporary registration.
		const auto old = obs_hotkey_register_source(parent, name.data(), obs_module_text("Hotkey"),
			[](void *, obs_hotkey_id, obs_hotkey_t *, bool) {}, nullptr);
		if (old == OBS_INVALID_HOTKEY_ID)
			return;
		auto *binding = obs_hotkey_save(old);
		obs_hotkey_unregister(old);
		std::lock_guard lock(legacyBindingMutex);
		if (!legacyBinding && obs_data_array_count(binding)) {
			legacyBinding = binding;
			if (profileReady && frontendConfig)
				migrateLegacyBinding(frontendConfig());
		} else {
			obs_data_array_release(binding);
		}
#endif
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

#ifdef BG_NV12_BUFFER
	void fallbackToBgra()
	{
		nv12Fallback_ = true;
		blog(LOG_WARNING, "[BlurGuard] NV12 conversion failed. Resetting the delay buffer to BGRA.");
#ifndef OBS_CENSOR_TEST_BUILD
		publish(DiagnosticKind::bufferFormat, {}, 1, 1);
#endif
		clearSession();
	}
#endif

	void releaseTargets()
	{
		for (auto &slot : ring_) {
			if (slot.target)
				gs_texrender_destroy(slot.target);
			slot = {};
		}
#ifdef BG_NV12_BUFFER
		gs_texrender_destroy(nv12Capture_);
		nv12Capture_ = nullptr;
		nv12Buffer_->releaseDecoded();
#endif
#ifndef OBS_CENSOR_TEST_BUILD
		diagnosticBuffer_ = 0;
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
#ifndef OBS_CENSOR_TEST_BUILD
		publish(DiagnosticKind::bufferReset, diagnosticLastFrame_);
		diagnosticLastFrame_ = {};
#endif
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
#ifndef OBS_CENSOR_TEST_BUILD
		const auto start = os_gettime_ns();
#endif
		const auto frame = timeline_.push(tick);
#ifndef OBS_CENSOR_TEST_BUILD
		if (diagnosticLastFrame_.id.sequence && diagnosticLastFrame_.id.session != frame.id.session)
			publish(DiagnosticKind::bufferReset, diagnosticLastFrame_);
		diagnosticLastFrame_ = frame;
#endif
		auto &slot = ring_[frame.slot];
		slot.id = {};
		const auto pixels = native.width > maxWidth || native.height > maxHeight
			? fit(native, {maxWidth, maxHeight}) : native;
#ifdef BG_NV12_BUFFER
		const bool compatible = gs_get_device_type() == GS_DEVICE_DIRECT3D_11 && gs_nv12_available() &&
			nv12SizeSupported(pixels.width, pixels.height);
		if (!nv12Fallback_ && compatible && !nv12Buffer_->ready(nv12EffectPath_.get()))
			nv12Fallback_ = true;
		const bool useNv12 = compatible && !nv12Fallback_;
		auto *&target = useNv12 ? nv12Capture_ : slot.target;
#else
		auto *&target = slot.target;
#endif
		if (!beginTarget(target, pixels, native)) {
			timeline_.resolve(frame.id, Decision::failed);
#ifndef OBS_CENSOR_TEST_BUILD
			publish(DiagnosticKind::capture, frame, os_gettime_ns() - start);
			publish(DiagnosticKind::skipped, frame);
#endif
			return;
		}
		gs_blend_state_push();
		gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
		obs_source_video_render(parent);
		gs_blend_state_pop();
		gs_texrender_end(target);
		slot.id = frame.id;

#ifdef OBS_CENSOR_TEST_BUILD
		const auto number = frame.id.sequence;
		const bool marked = number == 180 || (number >= 420 && number <= 449);
		timeline_.resolve(frame.id, marked ? Decision::blocked : Decision::clean, tick);
#else
		++captured_;
		pollReadbacks();
		if (!stage(frame, gs_texrender_get_texture(target), native)) {
			++dropped_;
			publish(DiagnosticKind::skipped, frame);
			timeline_.resolve(frame.id, Decision::failed);
		}
#endif
#ifdef BG_NV12_BUFFER
		if (useNv12 && !nv12Buffer_->encode(gs_texrender_get_texture(target), slot.nv12, nv12EffectPath_.get())) {
			fallbackToBgra();
			return;
		}
		if (!reportedNv12_ || *reportedNv12_ != useNv12) {
			blog(LOG_INFO, "[BlurGuard] Delay buffer: %s (%ux%u)",
			     useNv12 ? "NV12" : "BGRA fallback", pixels.width, pixels.height);
			reportedNv12_ = useNv12;
		}
#endif
#ifndef OBS_CENSOR_TEST_BUILD
#ifdef BG_NV12_BUFFER
		diagnosticBuffer_ = useNv12 ? 2 : 1;
#else
		diagnosticBuffer_ = 1;
#endif
		publish(DiagnosticKind::capture, frame, os_gettime_ns() - start);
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
				publish(DiagnosticKind::skipped, *item.frame);
				if (SUCCEEDED(result))
					publish(DiagnosticKind::overload, *item.frame);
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
	std::atomic<bool> restored_{false};
	std::optional<SharedOptions> lastOptions_;
	std::atomic<uint64_t> optionsRevision_{};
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
#ifdef BG_NV12_BUFFER
	std::optional<Nv12Buffer> nv12Buffer_{std::in_place};
	std::unique_ptr<char, decltype(&bfree)> nv12EffectPath_{obs_module_file("nv12-buffer.effect"), bfree};
	gs_texrender_t *nv12Capture_{};
	bool nv12Fallback_{};
	std::optional<bool> reportedNv12_;
#endif
#ifndef OBS_CENSOR_TEST_BUILD
	std::atomic<unsigned> diagnosticBuffer_{};
	AudioSync audio_;
	const std::uint64_t diagnosticSource_{diagnostics.allocateSource()};
	AnalysisWorker worker_{diagnosticSource_};
	std::atomic<unsigned> diagnosticOptions_{};
	std::uint64_t diagnosticHeartbeat_{};
	OperatingMode diagnosticMode_{OperatingMode::switching};
	std::string_view diagnosticReason_{};
	Frame diagnosticLastFrame_{};
	Size diagnosticSize_{};
	bool diagnosticManual_{}, diagnosticBlurred_{}, diagnosticSourceLost_{};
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

#ifndef OBS_CENSOR_TEST_BUILD
const char *recordingText()
{
	const char *status = "Diagnostics.Idle";
	switch (diagnostics.state()) {
	case RecordingState::idle: break;
	case RecordingState::saved: status = "Diagnostics.Saved"; break;
	case RecordingState::limited: status = "Diagnostics.Limited"; break;
	case RecordingState::starting: status = "Diagnostics.Starting"; break;
	case RecordingState::recording: status = "Diagnostics.Recording"; break;
	case RecordingState::stopping: status = "Diagnostics.Stopping"; break;
	case RecordingState::error: status = "Diagnostics.Error"; break;
	}
	return obs_module_text(status);
}

std::string diagnosticsStatus()
{
	const auto sample = diagnostics.latest();
	std::string text = recordingText();
	text += "\n";
	text += obs_module_text("Diagnostics.Active");
	text += std::to_string(sample.active);
	text += obs_module_text("Diagnostics.Analyzed");
	text += std::to_string(sample.analyzed);
	text += obs_module_text("Diagnostics.Reused");
	text += std::to_string(sample.reused);
	text += obs_module_text("Diagnostics.Skipped");
	text += std::to_string(sample.skipped);
	text += obs_module_text("Diagnostics.Lost");
	text += std::to_string(sample.lost);
	return text;
}

std::string diagnosticsFolder()
{
	std::unique_ptr<char, decltype(&bfree)> dir(obs_module_config_path("diagnostics"), bfree);
	return dir ? dir.get() : "";
}

void startDiagnosticRecording()
{
	const auto path = diagnosticsFolder();
	if (!path.empty())
		diagnostics.startRecording(std::filesystem::path(std::u8string(path.begin(), path.end())));
}

bool startDiagnostics(obs_properties_t *props, obs_property_t *, void *)
{
	startDiagnosticRecording();
	obs_property_set_description(obs_properties_get(props, "diagnostics_status"), diagnosticsStatus().c_str());
	return true;
}

bool stopDiagnostics(obs_properties_t *props, obs_property_t *, void *)
{
	diagnostics.stopRecording();
	obs_property_set_description(obs_properties_get(props, "diagnostics_status"), diagnosticsStatus().c_str());
	return true;
}

void updateSettingsVisibility(obs_properties_t *props, obs_data_t *settings, const Filter *filter)
{
	const bool automatic = obs_data_get_int(settings, "operating_mode") != 1;
	const bool repair = automatic && (!filter || filter->needsModelFile());
	const bool detail = obs_data_get_int(settings, "model") == 640;
	obs_property_set_visible(obs_properties_get(props, "advanced_toggle"), automatic);
	obs_property_set_visible(obs_properties_get(props, "model_repair"), repair);
	obs_property_set_visible(obs_properties_get(props, "model_path_320"), repair && !detail);
	obs_property_set_visible(obs_properties_get(props, "model_path"), repair && detail);
	if (!automatic) {
		obs_property_set_visible(obs_properties_get(props, "advanced"), false);
		obs_property_set_description(obs_properties_get(props, "advanced_toggle"), obs_module_text("AdvancedShow"));
	}
}
#endif

obs_properties_t *properties(void *data)
{
	auto *props = obs_properties_create();
	auto *filter = static_cast<Filter *>(data);
#ifndef OBS_CENSOR_TEST_BUILD
	if (!filter || !filter->restored())
		obs_properties_add_text(props, "setup_help", obs_module_text("SetupHelp"), OBS_TEXT_INFO);
	auto *operatingMode = obs_properties_add_list(props, "operating_mode", obs_module_text("OperatingMode"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(operatingMode, obs_module_text("Mode.Auto"), 0);
	obs_property_list_add_int(operatingMode, obs_module_text("Mode.Manual"), 1);
	obs_property_set_modified_callback2(operatingMode,
		[](void *context, obs_properties_t *p, obs_property_t *, obs_data_t *settings) {
			updateSettingsVisibility(p, settings, static_cast<Filter *>(context));
			return true;
		}, filter);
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
	const std::string state = filter ? filter->status() : obs_module_text("Status.Warming");
	obs_properties_add_text(props, "state", state.c_str(), OBS_TEXT_INFO);
	obs_properties_add_button2(props, "refresh", obs_module_text("Refresh"),
		[](obs_properties_t *p, obs_property_t *, void *context) {
			auto *instance = static_cast<Filter *>(context);
			if (!instance)
				return false;
			obs_property_set_description(obs_properties_get(p, "state"), instance->status().c_str());
#ifndef OBS_CENSOR_TEST_BUILD
			obs_property_set_description(obs_properties_get(p, "diagnostics_status"), diagnosticsStatus().c_str());
			auto *settings = instance->savedSettings();
			updateSettingsVisibility(p, settings, instance);
			obs_data_release(settings);
#endif
			return true;
		}, nullptr);
#ifndef OBS_CENSOR_TEST_BUILD
	obs_properties_add_text(props, "diagnostics_status", diagnosticsStatus().c_str(), OBS_TEXT_INFO);
	obs_properties_add_button2(props, "diagnostics_start", obs_module_text("Diagnostics.Start"), startDiagnostics, nullptr);
	obs_properties_add_button2(props, "diagnostics_stop", obs_module_text("Diagnostics.Stop"), stopDiagnostics, nullptr);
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
	auto *group = obs_properties_add_group(props, "advanced", obs_module_text("Advanced"), OBS_GROUP_NORMAL, advanced);
	obs_property_set_visible(group, false);
	obs_properties_add_text(props, "model_repair", obs_module_text("ModelRepair"), OBS_TEXT_INFO);
	obs_properties_add_path(props, "model_path_320", obs_module_text("FastPath"), OBS_PATH_FILE, "ONNX (*.onnx)", nullptr);
	obs_properties_add_path(props, "model_path", obs_module_text("ModelPath"), OBS_PATH_FILE, "ONNX (*.onnx)", nullptr);
#endif
	return props;
}

} // namespace

#ifndef OBS_CENSOR_TEST_BUILD
namespace {
using SourceRef = std::unique_ptr<obs_source_t, decltype(&obs_source_release)>;

std::vector<SourceRef> collectFilters()
{
	std::vector<SourceRef> parents;
	obs_enum_sources([](void *data, obs_source_t *parent) {
		static_cast<std::vector<SourceRef> *>(data)->emplace_back(obs_source_get_ref(parent), obs_source_release);
		return true;
	}, &parents);
	std::vector<SourceRef> filters;
	for (const auto &parent : parents) {
		if (!parent)
			continue;
		obs_source_enum_filters(parent.get(), [](obs_source_t *, obs_source_t *filter, void *data) {
			if (std::string_view(obs_source_get_id(filter)) == filterId)
				static_cast<std::vector<SourceRef> *>(data)->emplace_back(obs_source_get_ref(filter), obs_source_release);
		}, &filters);
	}
	return filters;
}

bool migrateOptions()
{
	std::unique_ptr<char, decltype(&bfree)> file(obs_module_config_path("shared-v1.json"), bfree);
	if (!file)
		return false;
	optionsFile = file.get();
	const auto path = std::filesystem::u8path(optionsFile);
	std::filesystem::create_directories(path.parent_path());
	std::optional<SharedOptions> chosen;
	{
		std::lock_guard lock(optionsMutex);
		chosen = sharedOptions;
		if (chosen)
			chosen->value[SharedOptions::mode] = globalPause.load();
	}
	if (!chosen && std::filesystem::exists(path)) {
		SettingsRef stored(obs_data_create_from_json_file(file.get()), obs_data_release);
		if (!stored || obs_data_get_int(stored.get(), "schema") != 1)
			return false;
		chosen = SharedOptions::read(stored.get(), true);
		if (!chosen)
			return false;
		globalManual = obs_data_get_bool(stored.get(), "manual_blur");
	}
	std::vector<MigrationSource> sources;
	bool needsBackup = false;
	for (const auto &filter : collectFilters()) {
		if (!filter)
			continue;
		auto *parent = obs_filter_get_parent(filter.get());
		SettingsRef data(obs_source_get_settings(filter.get()), obs_data_release);
		auto options = SharedOptions::read(data.get());
		if (!options)
			return false;
		const bool saved = std::ranges::any_of(SharedOptions::keys, [&](auto key) {
			return obs_data_has_user_value(data.get(), key);
		});
		sources.push_back({obs_source_get_uuid(filter.get()), *options, parent && obs_source_active(parent),
				   obs_source_enabled(filter.get()), saved});
		needsBackup |= !obs_data_get_bool(data.get(), "blurguard_shared_v1");
	}
	if (needsBackup) {
		const auto backup = optionsFile + ".before-" + std::to_string(os_gettime_ns()) + ".json";
		if (std::filesystem::exists(std::filesystem::u8path(backup)) || !saveMigration(backup.c_str(), sources))
			return false;
	}
	if (!chosen) {
		if (const auto *winner = chooseSource(sources))
			chosen = winner->options;
	}
	if (chosen) {
		const auto changed = std::ranges::count_if(sources, [&](auto &s) { return s.options != *chosen; });
		blog(LOG_INFO, "[BlurGuard] Shared settings: %zu filters, %zu different, backup=%d",
		     sources.size(), static_cast<size_t>(changed), int(needsBackup));
		std::lock_guard lock(optionsMutex);
		sharedOptions = chosen;
		globalPause = chosen->value[SharedOptions::mode] != 0;
		++sharedRevision;
	}
	return true;
}

void prepareSharedOptions()
{
	sharedPhase = SharedPhase::loading;
	try {
		if (migrateOptions()) {
			sharedPhase = SharedPhase::ready;
			saveOptions(nullptr, true, nullptr);
			return;
		}
	} catch (...) {
		// Never overwrite individual values if the snapshot cannot be read or verified.
	}
	sharedPhase = SharedPhase::failed;
	blog(LOG_ERROR, "[BlurGuard] Shared settings migration aborted. Check shared-v1.json and backup permissions.");
}

std::vector<DockFilter> dockFilters()
{
	std::vector<DockFilter> result;
	for (const auto &filter : collectFilters()) {
		if (!filter)
			continue;
		SourceRef parent(obs_source_get_ref(obs_filter_get_parent(filter.get())), obs_source_release);
		if (!parent)
			continue;
		auto *instance = static_cast<Filter *>(obs_obj_get_data(filter.get()));
		if (!instance)
			continue;
		const bool active = obs_source_active(parent.get());
		const auto name = std::string(obs_source_get_name(parent.get())) + " / " + obs_source_get_name(filter.get());
		result.push_back({obs_source_get_uuid(filter.get()), name, active, instance->dockStatus(active)});
	}
	std::ranges::sort(result, [](const DockFilter &a, const DockFilter &b) {
		return a.name == b.name ? a.id < b.id : a.name < b.name;
	});
	return result;
}

std::string dockDetails(const char *id)
{
	const SourceRef source(obs_get_source_by_uuid(id), obs_source_release);
	if (source && std::string_view(obs_source_get_id(source.get())) == filterId) {
		if (auto *filter = static_cast<Filter *>(obs_obj_get_data(source.get())))
			return filter->sessionDetails();
	}
	return {};
}
std::optional<ProtectionCheck> dockInspect(const char *id)
{
	const SourceRef source(obs_get_source_by_uuid(id), obs_source_release);
	if (source && std::string_view(obs_source_get_id(source.get())) == filterId) {
		if (auto *filter = static_cast<Filter *>(obs_obj_get_data(source.get())))
			return filter->inspectProtection();
	}
	return std::nullopt;
}

bool dockResetFilter(const char *id)
{
	const SourceRef source(obs_get_source_by_uuid(id), obs_source_release);
	if (source && std::string_view(obs_source_get_id(source.get())) == filterId) {
		if (auto *filter = static_cast<Filter *>(obs_obj_get_data(source.get()))) {
			filter->resetFilter();
			return true;
		}
	}
	return false;
}
} // namespace
#endif

bool obs_module_load(void)
{
	globalManual = false;
	globalPause = false;
	const auto callback = [](void *state, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		if (pressed) {
			toggle(*static_cast<std::atomic<bool> *>(state));
#ifndef OBS_CENSOR_TEST_BUILD
			requestOptionsSave();
#endif
		}
	};
#ifndef OBS_CENSOR_TEST_BUILD
	const auto frontend = GetModuleHandleW(L"obs-frontend-api.dll");
	if (frontend) {
		createHotkeyGroup();
		diagnostics.startService();
	}
	if (hotkeyGroup) {
		manualHotkey = obs_hotkey_register_output(hotkeyGroup, manualHotkeyName,
			obs_module_text("Hotkey.Manual"), callback, &globalManual);
		pauseHotkey = obs_hotkey_register_output(hotkeyGroup, pauseHotkeyName,
			obs_module_text("Hotkey.Analysis"), callback, &globalPause);
	} else
#endif
	{
		const auto manualLabel = std::string("BlurGuard — ") + obs_module_text("Hotkey.Manual");
		const auto pauseLabel = std::string("BlurGuard — ") + obs_module_text("Hotkey.Analysis");
		manualHotkey = obs_hotkey_register_frontend(manualHotkeyName, manualLabel.c_str(), callback, &globalManual);
		pauseHotkey = obs_hotkey_register_frontend(pauseHotkeyName, pauseLabel.c_str(), callback, &globalPause);
	}
#ifndef OBS_CENSOR_TEST_BUILD
	connectFrontend(frontend);
#endif
	obs_source_info info{};
#ifdef OBS_CENSOR_TEST_BUILD
	info.id = "obs_censor_test_filter";
#else
	info.id = filterId;
	info.get_defaults = [](obs_data_t *settings) {
		obs_data_set_default_int(settings, "operating_mode", 0);
		obs_data_set_default_int(settings, "model", 320);
		obs_data_set_default_int(settings, "blur", 50);
		obs_data_set_default_int(settings, "sensitivity", 85);
		obs_data_set_default_int(settings, "hold_ms", 2000);
		obs_data_set_default_int(settings, "lead_ms", 1000);
		obs_data_set_default_bool(settings, "hide_male_breast", Detector::hideMaleByDefault);
	};
	info.load = [](void *data, obs_data_t *settings) { static_cast<Filter *>(data)->load(settings); };
	info.save = [](void *, obs_data_t *settings) {
		if (!obs_data_has_user_value(settings, "sensitivity"))
			obs_data_set_int(settings, "sensitivity", obs_data_get_int(settings, "sensitivity"));
		if (!obs_data_has_user_value(settings, "blurguard_settings_version"))
			obs_data_set_int(settings, "blurguard_settings_version", settingsVersion);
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
	info.update = [](void *data, obs_data_t *settings) { static_cast<Filter *>(data)->update(settings, true); };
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
#ifndef OBS_CENSOR_TEST_BUILD
	createStatusDock(frontend, {dockFilters, dockDetails,
		[] { return diagnostics.state(); }, recordingText, diagnosticsFolder, startDiagnosticRecording,
		[] { diagnostics.stopRecording(); }, [] { diagnostics.resetSession(); },
		[] { return globalPause.load(); }, [](bool value) { globalPause = value; requestOptionsSave(); },
		[] { return globalManual.load(); }, [](bool value) { globalManual = value; requestOptionsSave(); },
		dockInspect, dockResetFilter});
#endif
	return true;
}

void obs_module_unload(void)
{
#ifndef OBS_CENSOR_TEST_BUILD
	destroyStatusDock();
	diagnostics.stopService();
	if (removeFrontendCallback)
		removeFrontendCallback(onFrontendEvent, nullptr);
	if (removeSaveCallback)
		removeSaveCallback(saveOptions, nullptr);
	obs_data_array_release(legacyBinding);
	if (hotkeyGroup)
		signal_handler_disconnect(obs_get_signal_handler(), "hotkey_bindings_changed", onBindingChanged, nullptr);
#endif
	if (manualHotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(manualHotkey);
	if (pauseHotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(pauseHotkey);
#ifndef OBS_CENSOR_TEST_BUILD
	obs_output_release(hotkeyGroup);
#endif
}
