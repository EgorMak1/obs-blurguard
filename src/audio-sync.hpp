#pragma once

#include <obs-module.h>

#include "audio-offset-activation.hpp"

#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace censor {

// A source's offset is shared across scenes. Track its owner and original
// value, including across scene collection saves and OBS restarts.
class AudioSync {
public:
	enum class Status { unavailable, waiting, applied };

	Status status() const
	{
		std::lock_guard lock(mutex_);
		if (!assigned_)
			return Status::unavailable;
		auto *target = obs_weak_source_get_source(assigned_);
		if (!target)
			return Status::unavailable;
		const auto offset = obs_source_get_sync_offset(target);
		obs_source_release(target);
		const auto expected = bindings_.at(assigned_).expected;
		if (offset == expected)
			return Status::applied;
		return offset == expected - AudioOffsetActivation::step ? Status::waiting : Status::unavailable;
	}

	static std::optional<int64_t> inspectOffset(obs_source_t *filter, const char *selected)
	{
		auto *target = findTarget(filter, selected);
		if (!target)
			return std::nullopt;
		const auto offset = obs_source_get_sync_offset(target);
		obs_source_release(target);
		return offset;
	}

	void update(obs_source_t *filter, const char *selected)
	{
		std::lock_guard lock(mutex_);
		auto *target = obs_source_enabled(filter) ? findTarget(filter, selected) : nullptr;
		if (assigned_ && (!target || !obs_weak_source_references_source(assigned_, target)))
			restoreLocked();
		if (target) {
			if (!assigned_)
				apply(filter, target);
			obs_source_release(target);
		}
	}

	void restore(obs_source_t *)
	{
		std::lock_guard lock(mutex_);
		restoreLocked();
	}

private:
	static constexpr int64_t delay = AudioOffsetActivation::delay;
	static constexpr char owner[] = "obs_censor_audio_owner";
	static constexpr char original[] = "obs_censor_audio_original";
	static constexpr char applied[] = "obs_censor_audio_applied";
	inline static std::mutex mutex_;
	// A capture can be shared by multiple filters. Keep one callback and
	// restore the baseline only when the last automatic user lets go.
	struct Binding {
		unsigned users{};
		int64_t expected{};
		AudioOffsetActivation activation;
	};
	inline static std::unordered_map<obs_weak_source_t *, Binding> bindings_;
	obs_weak_source_t *assigned_{};

	static obs_source_t *findTarget(obs_source_t *filter, const char *selected)
	{
		auto *parent = obs_filter_get_parent(filter);
		if (!selected || !*selected || !parent)
			return nullptr;
		auto *target = std::strcmp(selected, "capture") == 0 ? obs_source_get_ref(parent)
								   : obs_get_source_by_uuid(selected);
		if (target && !isSupported(target, parent)) {
			obs_source_release(target);
			return nullptr;
		}
		return target;
	}

	static bool isSupported(obs_source_t *target, obs_source_t *parent)
	{
		const auto *id = obs_source_get_id(target);
		return id && ((target == parent && std::strcmp(id, "window_capture") == 0) ||
			      std::strcmp(id, "wasapi_process_output_capture") == 0);
	}

	void apply(obs_source_t *filter, obs_source_t *target)
	{
		auto *weak = obs_source_get_weak_source(target);
		auto [it, first] = bindings_.try_emplace(weak);
		auto &binding = it->second;
		if (first) {
			auto *data = obs_source_get_private_settings(target);
			const auto offset = obs_source_get_sync_offset(target);
			const auto previous = obs_data_get_int(data, applied);
			const bool saved = *obs_data_get_string(data, owner) &&
				obs_data_has_user_value(data, original) && previous > AudioOffsetActivation::step;
			const bool resuming = saved && (offset == previous || offset == previous - AudioOffsetActivation::step);
			const auto base = resuming ? obs_data_get_int(data, original) : offset;
			// Respect the OBS mixer range. A user edit made while active
			// must also survive saving and reloading the scene collection.
			if ((saved && !resuming) || base < -950'000'000LL || base > 20'000'000'000LL - delay) {
				if (saved)
					clear(data);
				obs_data_release(data);
				bindings_.erase(it);
				obs_weak_source_release(weak);
				return;
			}
			// Old setups often have exactly 2000 ms entered manually.
			binding.expected = base == delay ? delay : base + delay;
			obs_data_set_string(data, owner, obs_source_get_uuid(filter));
			obs_data_set_int(data, original, base);
			obs_data_set_int(data, applied, binding.expected);
			obs_data_release(data);
			binding.activation.attach(target, binding.expected);
		}
		++binding.users;
		assigned_ = weak;
	}

	static void clear(obs_data_t *data)
	{
		obs_data_unset_user_value(data, owner);
		obs_data_unset_user_value(data, original);
		obs_data_unset_user_value(data, applied);
	}

	void restoreLocked()
	{
		if (!assigned_)
			return;
		auto *weak = assigned_;
		assigned_ = nullptr;
		auto it = bindings_.find(weak);
		auto &binding = it->second;
		if (--binding.users == 0) {
			if (auto *target = obs_weak_source_get_source(weak)) {
				binding.activation.detach(target);
				auto *data = obs_source_get_private_settings(target);
				const auto offset = obs_source_get_sync_offset(target);
				if (*obs_data_get_string(data, owner) && obs_data_has_user_value(data, original) &&
				    obs_data_get_int(data, applied) == binding.expected &&
				    (offset == binding.expected || offset == binding.expected - AudioOffsetActivation::step))
					obs_source_set_sync_offset(target, obs_data_get_int(data, original));
				clear(data);
				obs_data_release(data);
				obs_source_release(target);
			}
			bindings_.erase(it);
		}
		obs_weak_source_release(weak);
	}
};

} // namespace censor
