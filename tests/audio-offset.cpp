#include <obs.h>
#include <util/platform.h>
#include "audio-offset-activation.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace {
constexpr uint32_t rate = 48000;
constexpr uint32_t block = 480;
constexpr uint64_t ns = 1'000'000'000;

struct Probe {
	std::atomic<uint64_t> onset{};
};

void observe(void *opaque, size_t, audio_data *data)
{
	auto &probe = *static_cast<Probe *>(opaque);
	const auto *samples = reinterpret_cast<const float *>(data->data[0]);
	for (uint32_t i = 0; i < data->frames; ++i) {
		if (std::abs(samples[i]) > 0.1f) {
			uint64_t none = 0;
			probe.onset.compare_exchange_strong(none, data->timestamp + i * ns / rate);
			return;
		}
	}
}

bool run(int offsetMs, bool fullBuffer, bool changeDuringPlayback, bool activate)
{
	obs_audio_info2 settings{rate, SPEAKERS_MONO, 960, fullBuffer};
	if (!obs_reset_audio2(&settings))
		return false;
	obs_video_info video{};
	video.graphics_module = "./libobs-d3d11.dll";
	video.fps_num = 60;
	video.fps_den = 1;
	video.base_width = video.output_width = 320;
	video.base_height = video.output_height = 180;
	video.output_format = VIDEO_FORMAT_BGRA;
	video.colorspace = VIDEO_CS_SRGB;
	if (obs_reset_video(&video) != OBS_VIDEO_SUCCESS)
		return false;
	obs_source_info info{};
	info.id = "blurguard_offset_probe";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = [](void *) { return "Audio offset probe"; };
	info.create = [](obs_data_t *, obs_source_t *source) -> void * { return source; };
	info.destroy = [](void *) {};
	obs_register_source(&info);
	auto *tone = obs_source_create(info.id, "Tone", nullptr, nullptr);
	auto *silence = obs_source_create(info.id, "Undelayed silent channel", nullptr, nullptr);
	if (!tone || !silence)
		return false;
	if (!changeDuringPlayback)
		obs_source_set_sync_offset(tone, offsetMs * 1'000'000LL);
	obs_set_output_source(0, tone);
	obs_set_output_source(1, silence);
	Probe probe;
	censor::AudioOffsetActivation activation;
	obs_add_raw_audio_callback(0, nullptr, observe, &probe);
	std::array<float, block> samples{}, zeros{};
	obs_source_audio data{};
	data.frames = block;
	data.samples_per_sec = rate;
	data.speakers = SPEAKERS_MONO;
	data.format = AUDIO_FORMAT_FLOAT_PLANAR;
	const auto start = os_gettime_ns();
	const auto wall = std::chrono::steady_clock::now();
	for (uint64_t n = 0; n < 520; ++n) {
		std::this_thread::sleep_until(wall + std::chrono::milliseconds(n * 10));
		if (changeDuringPlayback && n == 60) {
			if (activate)
				activation.attach(tone);
			else
				obs_source_set_sync_offset(tone, offsetMs * 1'000'000LL);
		}
		data.timestamp = start + n * 10'000'000;
		data.data[0] = reinterpret_cast<const uint8_t *>(zeros.data());
		obs_source_output_audio(silence, &data);
		samples.fill(n >= 100 && n < 110 ? 0.5f : 0.0f);
		data.data[0] = reinterpret_cast<const uint8_t *>(samples.data());
		obs_source_output_audio(tone, &data);
	}
	obs_remove_raw_audio_callback(0, observe, &probe);
	if (activate)
		activation.detach(tone);
	obs_set_output_source(0, nullptr);
	obs_set_output_source(1, nullptr);
	obs_source_release(tone);
	obs_source_release(silence);
	obs_wait_for_destroy_queue();
	if (!probe.onset)
		return false;
	const double delay = (int64_t(probe.onset.load()) - int64_t(start + ns)) / 1e6;
	std::printf("Requested %d ms, measured %.2f ms at OBS mixed output (offset changed during playback: %s, fixed 960 ms buffering: %s)\n",
		    offsetMs, delay, changeDuringPlayback ? "yes" : "no", fullBuffer ? "yes" : "no");
	return std::abs(delay - offsetMs) <= 50;
}
}

int main(int argc, char **argv)
{
	if ((argc != 2 && argc != 3) || !obs_startup("en-US", nullptr, nullptr))
		return 2;
	const std::string_view mode = argc == 3 ? argv[2] : "";
	const bool success = run(std::atoi(argv[1]), mode == "fixed", mode == "live" || mode == "rearm", mode == "rearm");
	obs_shutdown();
	return success ? 0 : 1;
}
