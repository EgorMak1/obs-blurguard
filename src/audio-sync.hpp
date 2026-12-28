#pragma once

#include <obs-module.h>

#include "audio-offset-activation.hpp"

#include <cstring>
#include <mutex>
#include <string>

namespace censor {

// A source's offset is shared across scenes. Track its owner and original
// value, including across scene collection saves and OBS restarts.
class AudioSync {
public:
	void update(obs_source_t *filter, const char *selected)
	{
		std::lock_guard lock(mutex_);
		auto *parent = obs_filter_get_parent(filter);
		auto *target = selected && *selected && parent && obs_source_enabled(filter)
			? (std::strcmp(selected, "capture") == 0 ? obs_source_get_ref(parent)
							      : obs_get_source_by_uuid(selected))
			: nullptr;
		if (target && !isSupported(target, parent)) {
			obs_source_release(target);
			target = nullptr;
		}
		const std::string id = target ? obs_source_get_uuid(target) : "";
		if (!assigned_.empty() && id != assigned_)
			restoreLocked(filter);
		if (target) {
			apply(filter, target);
			assigned_ = id;
			obs_source_release(target);
		}
	}

	void restore(obs_source_t *filter)
	{
		std::lock_guard lock(mutex_);
		restoreLocked(filter);
	}

private:
	static constexpr int64_t delay = AudioOffsetActivation::delay;
	static constexpr char owner[] = "obs_censor_audio_owner";
	static constexpr char original[] = "obs_censor_audio_original";
	static constexpr char applied[] = "obs_censor_audio_applied";
	inline static std::mutex mutex_;
	std::string assigned_;
	AudioOffsetActivation activation_;
	bool attached_{};

	static bool isSupported(obs_source_t *target, obs_source_t *parent)
	{
		const auto *id = obs_source_get_id(target);
		return id && ((target == parent && std::strcmp(id, "window_capture") == 0) ||
			      std::strcmp(id, "wasapi_process_output_capture") == 0);
	}

	void apply(obs_source_t *filter, obs_source_t *target)
	{
		if (attached_)
			return;
		auto *data = obs_source_get_private_settings(target);
		const auto offset = obs_source_get_sync_offset(target);
		const auto *currentOwner = obs_data_get_string(data, owner);
		const bool unowned = !*currentOwner;
		const bool ours = !unowned && std::strcmp(currentOwner, obs_source_get_uuid(filter)) == 0;
		if (unowned && (offset == 0 || offset == delay)) {
			obs_data_set_string(data, owner, obs_source_get_uuid(filter));
			obs_data_set_int(data, original, offset);
			obs_data_set_int(data, applied, delay);
			activation_.attach(target);
			attached_ = true;
		} else if (ours && (offset == 0 || offset == delay || offset == AudioOffsetActivation::stagingOffset)) {
			activation_.attach(target);
			attached_ = true;
		}
		obs_data_release(data);
	}

	void restoreLocked(obs_source_t *filter)
	{
		if (assigned_.empty())
			return;
		auto *target = obs_get_source_by_uuid(assigned_.c_str());
		assigned_.clear();
		const bool wasAttached = attached_;
		attached_ = false;
		if (!target)
			return;
		if (wasAttached)
			activation_.detach(target);
		auto *data = obs_source_get_private_settings(target);
		if (std::strcmp(obs_data_get_string(data, owner), obs_source_get_uuid(filter)) == 0) {
			const auto offset = obs_source_get_sync_offset(target);
			if (offset == obs_data_get_int(data, applied) || offset == AudioOffsetActivation::stagingOffset)
				obs_source_set_sync_offset(target, obs_data_get_int(data, original));
			obs_data_unset_user_value(data, owner);
			obs_data_unset_user_value(data, original);
			obs_data_unset_user_value(data, applied);
		}
		obs_data_release(data);
		obs_source_release(target);
	}
};

} // namespace censor
