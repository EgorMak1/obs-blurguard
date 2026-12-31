#include "audio-sync.hpp"

#include <array>
#include <cstdio>
#include <string>

namespace {
constexpr int64_t ms = 1'000'000;
int errors;
void check(bool value, const char *label)
{
	if (!value) {
		std::fprintf(stderr, "FAILED %s\n", label);
		++errors;
	}
}

void addType(const char *id, bool filter = false)
{
	obs_source_info info{};
	info.id = id;
	info.type = filter ? OBS_SOURCE_TYPE_FILTER : OBS_SOURCE_TYPE_INPUT;
	info.output_flags = filter ? OBS_SOURCE_VIDEO : (OBS_SOURCE_AUDIO | OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW);
	info.get_name = [](void *) { return "Test"; };
	info.create = [](obs_data_t *, obs_source_t *s) -> void * { return s; };
	info.destroy = [](void *) {};
	info.get_width = info.get_height = [](void *) { return 16u; };
	info.video_render = [](void *, gs_effect_t *) {};
	obs_register_source(&info);
}

void sendPackets(obs_source_t *source)
{
	std::array<float, 480> silence{};
	obs_source_audio data{};
	data.data[0] = reinterpret_cast<const uint8_t *>(silence.data());
	data.frames = 480;
	data.samples_per_sec = 48000;
	data.format = AUDIO_FORMAT_FLOAT_PLANAR;
	data.speakers = SPEAKERS_MONO;
	for (int n = 1; n <= 3; ++n) {
		data.timestamp = n * 10 * ms;
		obs_source_output_audio(source, &data);
	}
}
}

int main()
{
	if (!obs_startup("en-US", nullptr, nullptr))
		return 2;
	obs_audio_info config{48000, SPEAKERS_MONO};
	if (!obs_reset_audio(&config))
		return 2;
	addType("window_capture");
	addType("wasapi_process_output_capture");
	addType("wasapi_input_capture");
	addType("test_filter", true);
	auto *parent = obs_source_create("window_capture", "window", nullptr, nullptr);
	auto *app = obs_source_create("wasapi_process_output_capture", "film", nullptr, nullptr);
	auto *mic = obs_source_create("wasapi_input_capture", "mic", nullptr, nullptr);
	auto *filter = obs_source_create_private("test_filter", "A", nullptr);
	auto *other = obs_source_create_private("test_filter", "B", nullptr);
	if (!parent || !app || !mic || !filter || !other)
		return 2;
	obs_source_filter_add(parent, filter);
	obs_source_filter_add(parent, other);
	if (obs_filter_get_parent(filter) != parent)
		return 2;
	const std::string id = obs_source_get_uuid(app);
	censor::AudioSync sync, second;
	auto offset = [&] { return obs_source_get_sync_offset(app); };
	for (int base : {0, 80, -45, 2000}) {
		obs_source_set_sync_offset(app, base * ms);
		for (int repeat = 0; repeat < 2; ++repeat) {
			sync.update(filter, id.c_str());
			sync.update(filter, id.c_str());
			sendPackets(app);
			std::printf("base=%d automatic=%lld ms\n", base, offset() / ms);
			check(offset() == (base == 2000 ? 2000 : base + 2000) * ms, "automatic");
			check(sync.status() == censor::AudioSync::Status::applied, "applied");
			sync.restore(filter);
			check(offset() == base * ms, "manual restore");
		}
	}
	obs_source_set_sync_offset(app, 80 * ms);
	sync.update(filter, id.c_str());
	auto *saved = obs_save_source(app);
	auto *snapshot = obs_data_create_from_json(obs_data_get_json(saved));
	obs_data_release(saved);
	sync.restore(filter);
	check(offset() == 80 * ms, "cancel during staging");
	obs_source_release(app);
	obs_wait_for_destroy_queue();
	app = obs_load_source(snapshot);
	obs_data_release(snapshot);
	if (!app || id != obs_source_get_uuid(app))
		return 2;
	sync.update(filter, id.c_str());
	sendPackets(app);
	check(offset() == 2080 * ms, "reload during staging");
	second.update(other, id.c_str());
	sync.restore(filter);
	check(offset() == 2080 * ms, "shared source still in use");
	second.restore(other);
	check(offset() == 80 * ms, "last owner restores");
	sync.update(filter, id.c_str());
	obs_source_set_sync_offset(app, 31 * ms);
	sendPackets(app);
	sync.update(filter, id.c_str());
	sync.restore(filter);
	check(offset() == 31 * ms, "external edit");
	sync.update(filter, "capture");
	sendPackets(parent);
	check(obs_source_get_sync_offset(parent) == 2000 * ms, "window audio");
	sync.update(filter, obs_source_get_uuid(mic));
	check(!obs_source_get_sync_offset(parent) && !obs_source_get_sync_offset(mic), "microphone excluded");
	sync.restore(filter);
	obs_source_filter_remove(parent, filter);
	obs_source_filter_remove(parent, other);
	for (auto *s : {filter, other, parent, app, mic})
		obs_source_release(s);
	obs_wait_for_destroy_queue();
	obs_shutdown();
	return errors ? 1 : 0;
}
