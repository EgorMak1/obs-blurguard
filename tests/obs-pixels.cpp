#include <obs-module.h>
#include <graphics/vec4.h>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {

constexpr uint32_t width = 320;
constexpr uint32_t height = 180;
constexpr uint64_t delay = 2'000'000'000;
constexpr uint64_t lead = 1'000'000'000;
constexpr uint64_t hold = 2'000'000'000;
constexpr uint32_t auditThrough = 590;
constexpr uint32_t recordLimit = 1024;
constexpr uint32_t bitWidth = 24;
constexpr uint32_t bitCount = 10;
constexpr uint32_t markerInset = 40;

struct Audit {
	std::array<uint64_t, recordLimit> captureTime{};
	std::atomic<uint32_t> captured{};
	std::atomic<uint32_t> inspected{};
	std::atomic<uint32_t> clean{};
	std::atomic<uint32_t> startupBlack{};
	std::atomic<uint32_t> scheduledBlack{};
	std::atomic<uint32_t> holdBlack{};
	std::atomic<uint32_t> singleBlack{};
	std::atomic<uint32_t> seriesFirstBlack{};
	std::atomic<uint32_t> errors{};
	std::atomic<uint64_t> maxLateness{};
	std::atomic<uint64_t> manualStart{};
	std::atomic<uint64_t> manualUntil{};
	std::atomic<uint64_t> resumeFrom{};
	std::atomic<uint32_t> manualBlack{};
	std::atomic<uint32_t> resumed{};
	std::atomic<uint32_t> motion[2]{};
	bool fallback{};
	uint32_t expected{};
};

Audit *audit;

struct Pattern {
	bool underlay;
	std::array<gs_texture_t *, 2> textures{};
};

void *createPattern(obs_data_t *settings, obs_source_t *source)
{
	signal_handler_add(obs_source_get_signal_handler(source), "void hooked(ptr source)");
	signal_handler_add(obs_source_get_signal_handler(source), "void unhooked(ptr source)");
	proc_handler_add(obs_source_get_proc_handler(source), "void get_hooked(out bool hooked)",
		[](void *, calldata_t *data) { calldata_set_bool(data, "hooked", true); }, nullptr);
	auto *pattern = new Pattern{obs_data_get_bool(settings, "underlay")};
	if (!pattern->underlay) {
		std::array<uint8_t, width * height * 4> pixels;
		obs_enter_graphics();
		for (uint32_t phase = 0; phase < 2; ++phase) {
			for (uint32_t y = 0; y < height; ++y) {
				for (uint32_t x = 0; x < width; ++x) {
					const auto base = (y * width + x) * 4;
					const uint8_t level = (x + y) % 2 ? 255 : 96;
					const bool red = x < (phase ? 200u : 120u);
					pixels[base] = red ? 0 : level;
					pixels[base + 1] = 0;
					pixels[base + 2] = red ? level : 0;
					pixels[base + 3] = 255;
				}
			}
			const uint8_t *data = pixels.data();
			pattern->textures[phase] = gs_texture_create(width, height, GS_BGRA, 1, &data, 0);
		}
		obs_leave_graphics();
	}
	return pattern;
}

void solid(gs_effect_t *effect, float r, float g, float b, uint32_t w, uint32_t h)
{
	vec4 color;
	vec4_set(&color, r, g, b, 1.0f);
	gs_effect_set_vec4(gs_effect_get_param_by_name(effect, "color"), &color);
	while (gs_effect_loop(effect, "Solid"))
		gs_draw_sprite(nullptr, 0, w, h);
}

void renderPattern(void *data, gs_effect_t *)
{
	const auto *pattern = static_cast<Pattern *>(data);
	auto *effect = obs_get_base_effect(OBS_EFFECT_SOLID);
	if (pattern->underlay) {
		solid(effect, 0.0f, 1.0f, 0.0f, width, height);
		return;
	}

	const auto n = audit->captured.load(std::memory_order_relaxed) + 1;
	if (n < recordLimit) {
		audit->captureTime[n] = obs_get_video_frame_time();
		audit->captured.store(n, std::memory_order_release);
	}
	auto *texture = pattern->textures[(n / 30) % 2];
	auto *sprite = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_effect_set_texture(gs_effect_get_param_by_name(sprite, "image"), texture);
	while (gs_effect_loop(sprite, "Draw"))
		gs_draw_sprite(texture, 0, width, height);
	for (uint32_t bit = 0; bit < bitCount; ++bit) {
		if ((n & (1u << bit)) == 0)
			continue;
		gs_matrix_push();
		gs_matrix_translate3f(float(markerInset + bit * bitWidth), 0.0f, 0.0f);
		solid(effect, 1.0f, 1.0f, 1.0f, bitWidth, bitWidth);
		gs_matrix_pop();
	}
}

bool black(const uint8_t *pixel) { return pixel[0] <= 5 && pixel[1] <= 5 && pixel[2] <= 5; }

void inspectIndependent(void *data, video_data *frame)
{
	auto &test = *static_cast<Audit *>(data);
	const auto captured = test.captured.load(std::memory_order_acquire);
	if (!captured || frame->timestamp < test.captureTime[1])
		return;
	const auto *center = frame->data[0] + (height / 2) * frame->linesize[0] + (width / 2) * 4;
	const auto autoStart = test.resumeFrom.load();
	if (autoStart) {
		if (frame->timestamp < autoStart + 100'000'000)
			return;
		if (frame->timestamp < autoStart + 1'950'000'000) {
			black(center) ? ++test.startupBlack : ++test.errors;
		} else if (frame->timestamp >= autoStart + 2'200'000'000 && !black(center)) {
			++test.resumed;
		}
		return;
	}
	const auto manualStart = test.manualStart.load();
	if (manualStart) {
		if (frame->timestamp >= manualStart)
			black(center) ? ++test.manualBlack : ++test.errors;
		return;
	}
	uint32_t visible = 0;
	for (uint32_t bit = 0; bit < bitCount; ++bit) {
		const auto *pixel = frame->data[0] + 12 * frame->linesize[0] +
			(markerInset + bit * bitWidth + 12) * 4;
		if (pixel[1] >= 180)
			visible |= 1u << bit;
	}
	if (visible && visible <= captured && frame->timestamp >= test.captureTime[visible] &&
	    frame->timestamp - test.captureTime[visible] < 50'000'000)
		++test.clean;
}

void inspectFrame(void *data, video_data *frame)
{
	auto &test = *static_cast<Audit *>(data);
	const auto captured = test.captured.load(std::memory_order_acquire);
	if (!captured || frame->timestamp < test.captureTime[1])
		return;
	while (test.expected < captured && frame->timestamp >= test.captureTime[test.expected + 1] + delay)
		++test.expected;
	const auto expected = test.expected;
	if (expected > auditThrough + 180)
		return;
	const auto center = frame->data[0] + (height / 2) * frame->linesize[0] + (width / 2) * 4;
	const auto left = frame->data[0] + (height - 1) * frame->linesize[0];
	const auto right = left + 4 * (width - 1);
	const bool isBlack = black(center) && black(left) && black(right);
	const auto phase = (expected / 30) % 2;
	const auto color = phase ? 2 : 0;
	const bool isPattern = center[color] >= 80 && center[1] <= 20 && center[2 - color] <= 20;
	const auto manualStart = test.manualStart.load();
	const auto manualUntil = test.manualUntil.load();
	const bool manual = manualStart && frame->timestamp >= manualStart &&
		(!manualUntil || frame->timestamp < manualUntil);
	const auto recent = expected >= 420 ? (expected > 449 ? 449 : expected) : (expected >= 180 ? 180 : 0);
	const bool marked = expected == 180 || (expected >= 420 && expected <= 449);
	const bool held = recent && !marked && test.captureTime[expected] <= test.captureTime[recent] + hold;
	const auto future = expected < 180 ? 180 : expected < 420 ? 420 : 0;
	const bool early = expected && future && uint32_t(future) <= captured &&
		test.captureTime[expected] + lead >= test.captureTime[future];
	const auto resumeFrom = test.resumeFrom.load();
	const bool transition = expected > auditThrough && !manual && (!resumeFrom || frame->timestamp < resumeFrom);

	if (transition)
		return;
	if (!expected || marked || held || early || manual) {
		bool covered = isBlack;
		if (expected && !test.fallback) {
			// Inspect coarse colors and motion in the middle and loss of the
			// one-pixel checkerboard at both outer edges, including corners.
			covered = center[color] > center[2 - color] + 25;
			for (uint32_t y = 0; y < height && covered; ++y) {
				const auto *edge = frame->data[0] + y * frame->linesize[0];
				const auto *farEdge = edge + 4 * (width - 1);
				covered = edge[2] > 115 && edge[2] > edge[1] + 15 &&
					  farEdge[0] > 115 && farEdge[0] > farEdge[1] + 15 &&
					  std::abs(int(edge[2]) - int(edge[6])) < 16 &&
					  std::abs(int(farEdge[0]) - int(farEdge[-4])) < 16;
			}
			if (covered)
				++test.motion[phase];
		}
		if (!covered && test.errors.fetch_add(1) < 12)
			std::fprintf(stderr, "Expected %s at capture frame %u (RGB %u,%u,%u)\n",
				     !expected || test.fallback ? "opaque black" : "blur", expected,
				     center[2], center[1], center[0]);
		if (!expected && isBlack)
			++test.startupBlack;
		if (marked && covered)
			++test.scheduledBlack;
		if (held && covered)
			++test.holdBlack;
		if (manual && covered)
			++test.manualBlack;
		if (expected == 180 && covered)
			++test.singleBlack;
		if (expected == 420 && covered)
			++test.seriesFirstBlack;
	} else {
		uint32_t visible = 0;
		for (uint32_t bit = 0; bit < bitCount; ++bit) {
			const auto pixel = frame->data[0] + 12 * frame->linesize[0] +
				(markerInset + bit * bitWidth + 12) * 4;
			if (pixel[1] >= 180)
				visible |= 1u << bit;
		}
		if (isPattern && visible == expected) {
			++test.clean;
			const auto lateness = frame->timestamp - test.captureTime[visible] - delay;
			test.maxLateness = std::max(test.maxLateness.load(), lateness);
			if (expected > auditThrough && manualUntil)
				++test.resumed;
		} else if (test.errors.fetch_add(1) < 12) {
			std::fprintf(stderr, "Expected capture frame %u, saw %u (RGB %u,%u,%u)\n",
				     expected, visible, center[2], center[1], center[0]);
		}
	}
	test.inspected = expected;
}

bool waitFor(const std::atomic<uint32_t> &counter, uint32_t target, std::chrono::seconds timeout)
{
	const auto limit = std::chrono::steady_clock::now() + timeout;
	while (counter.load() < target && std::chrono::steady_clock::now() < limit)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	return counter.load() >= target;
}

obs_hotkey_id findHotkey()
{
	obs_hotkey_id found = OBS_INVALID_HOTKEY_ID;
	obs_enum_hotkeys([](void *data, obs_hotkey_id id, obs_hotkey_t *key) {
		if (!std::strstr(obs_hotkey_get_name(key), "obs_censor.toggle."))
			return true;
		*static_cast<obs_hotkey_id *>(data) = id;
		return false;
	}, &found);
	return found;
}

bool pressFrontendHotkey(const char *name, obs_key_t key)
{
	struct Lookup { const char *name; obs_hotkey_id id; unsigned count; };
	Lookup lookup{name, OBS_INVALID_HOTKEY_ID, 0};
	obs_enum_hotkeys([](void *data, obs_hotkey_id id, obs_hotkey_t *hotkey) {
		auto &found = *static_cast<Lookup *>(data);
		if (std::strcmp(obs_hotkey_get_name(hotkey), found.name) == 0) {
			++found.count;
			found.id = id;
		}
		return true;
	}, &lookup);
	if (lookup.count != 1)
		return false;
	obs_key_combination_t shortcut{0, key};
	obs_hotkey_load_bindings(lookup.id, &shortcut, 1);
	obs_hotkey_inject_event(shortcut, true);
	obs_hotkey_inject_event(shortcut, false);
	return true;
}

bool run(const char *modulePath, const char *dataPath, bool fallback, bool monitor, bool blackout, bool independent)
{
	obs_video_info video{};
	video.graphics_module = "./libobs-d3d11.dll";
	video.fps_num = 60;
	video.fps_den = 1;
	video.base_width = video.output_width = width;
	video.base_height = video.output_height = height;
	video.output_format = VIDEO_FORMAT_BGRA;
	video.colorspace = VIDEO_CS_SRGB;
	video.range = VIDEO_RANGE_FULL;
	video.scale_type = OBS_SCALE_DISABLE;
	if (obs_reset_video(&video) != OBS_VIDEO_SUCCESS) {
		std::fputs("Could not initialize OBS D3D11 video. Run from the OBS bin/64bit folder.\n", stderr);
		return false;
	}
	obs_module_t *module = nullptr;
	if (obs_open_module(&module, modulePath, dataPath) != MODULE_SUCCESS || !obs_init_module(module)) {
		std::fputs("Could not load the diagnostic module.\n", stderr);
		return false;
	}

	Audit test;
	test.fallback = fallback || blackout;
	audit = &test;
	obs_source_info info{};
	info.id = monitor ? "monitor_capture" : "window_capture";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.get_name = [](void *) { return "Synthetic Window Capture"; };
	info.create = createPattern;
	info.destroy = [](void *data) {
		auto *pattern = static_cast<Pattern *>(data);
		obs_enter_graphics();
		for (auto *texture : pattern->textures)
			gs_texture_destroy(texture);
		obs_leave_graphics();
		delete pattern;
	};
	info.get_width = [](void *) { return width; };
	info.get_height = [](void *) { return height; };
	info.video_render = renderPattern;
	obs_register_source(&info);

	auto *settings = obs_data_create();
	obs_data_set_bool(settings, "underlay", true);
	auto *underlay = obs_source_create(info.id, "Green underlay", settings, nullptr);
	obs_data_release(settings);
	auto *pattern = obs_source_create(info.id, "Frame numbers", nullptr, nullptr);
	auto *filterSettings = obs_data_create();
	if (blackout || independent)
		obs_data_set_int(filterSettings, "blur", 100);
	if (independent && !pressFrontendHotkey("BlurGuard.GlobalAnalysis", OBS_KEY_F11)) {
		obs_data_release(filterSettings);
		obs_source_release(pattern);
		obs_source_release(underlay);
		return false;
	}
	auto *filter = obs_source_create_private("obs_censor_test_filter", "Diagnostic filter", filterSettings);
	obs_data_release(filterSettings);
	auto *scene = obs_scene_create("OBS Censor pixel audit");
	if (!underlay || !pattern || !filter || !scene) {
		std::fputs("Could not create audit sources.\n", stderr);
		obs_scene_release(scene);
		obs_source_release(filter);
		obs_source_release(pattern);
		obs_source_release(underlay);
		return false;
	}
	obs_source_filter_add(pattern, filter);
	auto *underlayItem = obs_scene_add(scene, underlay);
	auto *patternItem = obs_scene_add(scene, pattern);
	const auto callback = independent ? inspectIndependent : inspectFrame;
	obs_add_raw_video_callback(nullptr, callback, &test);
	obs_set_output_source(0, obs_scene_get_source(scene));

	const bool audited = independent ? waitFor(test.clean, 20, std::chrono::seconds(4))
					 : waitFor(test.inspected, auditThrough, std::chrono::seconds(20));
	const auto hotkey = findHotkey();
	bool manualVerified = false;
	if (audited && hotkey != OBS_INVALID_HOTKEY_ID) {
		obs_key_combination_t shortcut{0, OBS_KEY_F12};
		obs_hotkey_load_bindings(hotkey, &shortcut, 1);
		if (independent) {
			if (!pressFrontendHotkey("BlurGuard.GlobalManual", OBS_KEY_F10))
				++test.errors;
		} else {
			obs_hotkey_inject_event(shortcut, true);
			obs_hotkey_inject_event(shortcut, false);
		}
		test.manualStart = os_gettime_ns() + 120'000'000;
		const bool closed = waitFor(test.manualBlack, 12, std::chrono::seconds(3));
		if (independent) {
			test.resumeFrom = obs_get_video_frame_time();
			if (!pressFrontendHotkey("BlurGuard.GlobalAnalysis", OBS_KEY_F11) ||
			    !pressFrontendHotkey("BlurGuard.GlobalManual", OBS_KEY_F10))
				++test.errors;
			manualVerified = closed && waitFor(test.resumed, 8, std::chrono::seconds(5));
		} else {
		// Release between renders. A tick's timestamp can precede its actual draw.
		obs_queue_task(OBS_TASK_GRAPHICS, [](void *data) {
			auto &state = *static_cast<Audit *>(data);
			const auto tick = obs_get_video_frame_time();
			state.resumeFrom = tick + 120'000'000;
			state.manualUntil = tick;
			obs_key_combination_t release{0, OBS_KEY_F12};
			obs_hotkey_inject_event(release, true);
			obs_hotkey_inject_event(release, false);
		}, &test, true);
		manualVerified = closed && waitFor(test.resumed, 12, std::chrono::seconds(3));
		}
	}

	obs_remove_raw_video_callback(callback, &test);
	obs_set_output_source(0, nullptr);
	obs_queue_task(OBS_TASK_GRAPHICS, [](void *) {}, nullptr, true);
	obs_sceneitem_remove(patternItem);
	obs_sceneitem_remove(underlayItem);
	obs_source_filter_remove(pattern, filter);
	obs_scene_release(scene);
	obs_source_release(filter);
	obs_source_release(pattern);
	obs_source_release(underlay);
	obs_wait_for_destroy_queue();
	std::printf("Captured %u, inspected through %u, clean %u, startup black %u, covered detections %u "
		    "(single %u, first series %u), covered hold %u, manual %u, resumed %u, motion %u/%u, "
		    "max delay excess %.2f ms, errors %u.\n",
		    test.captured.load(), test.inspected.load(), test.clean.load(), test.startupBlack.load(),
		    test.scheduledBlack.load(), test.singleBlack.load(), test.seriesFirstBlack.load(), test.holdBlack.load(),
		    test.manualBlack.load(), test.resumed.load(), test.motion[0].load(), test.motion[1].load(),
		    double(test.maxLateness.load()) / 1e6, test.errors.load());
	if (independent)
		return audited && manualVerified && !test.errors && test.startupBlack >= 80;
	return audited && manualVerified && !test.errors && test.clean >= 100 && test.startupBlack >= 90 &&
	       test.scheduledBlack >= 29 && test.singleBlack && test.seriesFirstBlack && test.holdBlack >= 55 &&
	       (test.fallback || (test.motion[0] >= 30 && test.motion[1] >= 30)) &&
	       test.maxLateness < 50'000'000;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 3 && argc != 4) {
		std::fputs("Usage from OBS bin/64bit: obs-pixels <test DLL> <module data directory>\n", stderr);
		return 2;
	}
	if (!obs_startup("en-US", nullptr, nullptr))
		return 1;
	const bool passed = run(argv[1], argv[2], argc == 4 && std::strcmp(argv[3], "fallback") == 0,
				argc == 4 && std::strcmp(argv[3], "monitor") == 0,
				argc == 4 && std::strcmp(argv[3], "blackout") == 0,
				argc == 4 && std::strcmp(argv[3], "independent") == 0);
	obs_shutdown();
	return passed ? 0 : 1;
}
