#pragma once

#include <obs.h>
#include <initializer_list>

namespace censor {

inline obs_data_t *copyWithDefaultFilterSettings(obs_data_t *current)
{
	auto *replacement = obs_data_create();
	obs_data_apply(replacement, current);
	for (const char *key : {"operating_mode", "model", "blur", "sensitivity", "hold_ms", "lead_ms",
				"hide_male_breast", "model_path", "model_path_320", "audio_source"})
		obs_data_unset_user_value(replacement, key);
	return replacement;
}

} // namespace censor
