#pragma once

#include <obs.h>

#include <atomic>

namespace censor {

// OBS 33.0.3 appends continuous audio using the previous queue position on
// the first transition from zero. A second transition from a nonzero offset
// makes it place the next packet at its adjusted timestamp.
class AudioOffsetActivation {
public:
	static constexpr int64_t delay = 2'000'000'000;
	static constexpr int64_t step = 1'000'000;

	void attach(obs_source_t *source, int64_t target = delay)
	{
		target_ = target;
		obs_source_add_audio_capture_callback(source, onAudio, this);
		rearm(source);
	}

	void detach(obs_source_t *source)
	{
		packets_ = 0;
		obs_source_remove_audio_capture_callback(source, onAudio, this);
	}

private:
	void rearm(obs_source_t *source)
	{
		obs_source_set_sync_offset(source, target_ - step);
		// One callback may already be in flight when the staging value is set.
		packets_ = 2;
	}

	static void onAudio(void *data, obs_source_t *source, const audio_data *, bool)
	{
		auto &self = *static_cast<AudioOffsetActivation *>(data);
		auto pending = self.packets_.load();
		if (!pending || !self.packets_.compare_exchange_strong(pending, pending - 1))
			return;
		if (pending == 1 && obs_source_get_sync_offset(source) == self.target_ - step)
			obs_source_set_sync_offset(source, self.target_);
	}

	std::atomic<unsigned> packets_{};
	int64_t target_{delay};
};

} // namespace censor
