#pragma once

#include <obs.h>
#include "detector.hpp"
#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace censor {

// Processing only. Source UUIDs, model file overrides, audio and hotkeys
// must never be copied between filters.
struct SharedOptions {
	enum Field : size_t { mode, model, blur, sensitivity, lead, hold, male, count };
	inline static constexpr std::array keys{"operating_mode", "model", "blur", "sensitivity",
					       "lead_ms", "hold_ms", "hide_male_breast"};
	std::array<long long, count> value{0, 320, 50, 85, 1000, 2000, Detector::hideMaleByDefault};
	bool operator==(const SharedOptions &) const = default;

	bool valid() const
	{
		constexpr std::array<long long, count> maxima{1, 640, 100, 99, 2000, 10000, 1};
		for (size_t i = 0; i < count; ++i)
			if (value[i] < 0 || value[i] > maxima[i])
				return false;
		return value[model] == 320 || value[model] == 640;
	}

	static std::optional<SharedOptions> read(obs_data_t *data, bool complete = false)
	{
		if (!data)
			return {};
		SharedOptions result;
		for (size_t i = 0; i < count; ++i) {
			const auto key = keys[i];
			if (!obs_data_has_user_value(data, key)) {
				if (complete)
					return {};
				if (!obs_data_has_default_value(data, key))
					continue;
			}
			auto *item = obs_data_item_byname(data, key);
			const bool correct = item && obs_data_item_gettype(item) == (i == male ? OBS_DATA_BOOLEAN : OBS_DATA_NUMBER)
				&& (i == male || obs_data_item_numtype(item) == OBS_DATA_NUM_INT);
			obs_data_item_release(&item);
			if (!correct)
				return {};
			result.value[i] = i == male ? obs_data_get_bool(data, key) : obs_data_get_int(data, key);
		}
		if (!complete && !obs_data_has_user_value(data, keys[model]) &&
		    *obs_data_get_string(data, "model_path") && !*obs_data_get_string(data, "model_path_320"))
			result.value[model] = 640;
		return result.valid() ? std::optional{result} : std::nullopt;
	}

	void write(obs_data_t *data) const
	{
		for (size_t i = 0; i < count; ++i) {
			if (i == male)
				obs_data_set_bool(data, keys[i], value[i] != 0);
			else
				obs_data_set_int(data, keys[i], value[i]);
		}
	}

	// A stale property sheet may only change fields the user actually edited.
	void merge(const SharedOptions &previous, const SharedOptions &edited)
	{
		for (size_t i = 0; i < count; ++i)
			if (previous.value[i] != edited.value[i])
				value[i] = edited.value[i];
	}
};

struct MigrationSource {
	std::string uuid;
	SharedOptions options;
	bool active{}, enabled{}, saved{};
};

inline const MigrationSource *chooseSource(const std::vector<MigrationSource> &sources)
{
	if (sources.empty())
		return nullptr;
	const auto rank = [](const MigrationSource &item) {
		return std::tuple{!item.saved, !(item.enabled && item.active), !item.enabled, item.uuid};
	};
	return &*std::min_element(sources.begin(), sources.end(),
				  [&](auto &a, auto &b) { return rank(a) < rank(b); });
}

using SettingsRef = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>;
inline SettingsRef newSettings()
{
	return {obs_data_create(), obs_data_release};
}

// The pre-migration snapshot is independent of the rotating .bak file.
inline bool saveMigration(const char *file, const std::vector<MigrationSource> &sources)
{
	auto snapshot = newSettings();
	for (const auto &source : sources) {
		if (source.uuid.empty() || !source.options.valid() ||
		    obs_data_has_user_value(snapshot.get(), source.uuid.c_str()))
			return false;
		auto entry = newSettings();
		source.options.write(entry.get());
		obs_data_set_obj(snapshot.get(), source.uuid.c_str(), entry.get());
	}
	if (sources.empty() || !obs_data_save_json_safe(snapshot.get(), file, "tmp", nullptr))
		return false;
	SettingsRef copy(obs_data_create_from_json_file(file), obs_data_release);
	if (!copy)
		return false;
	for (const auto &source : sources) {
		SettingsRef entry(obs_data_get_obj(copy.get(), source.uuid.c_str()), obs_data_release);
		if (SharedOptions::read(entry.get(), true) != source.options)
			return false;
	}
	return true;
}

} // namespace censor
