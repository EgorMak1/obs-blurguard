#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace censor {

struct BlurScale {
	uint32_t width;
	uint32_t height;
	float step;
};

inline BlurScale blurScale(uint32_t width, uint32_t height, int intensity)
{
	const float longest = static_cast<float>(std::max({width, height, 1u}));
	const float level = static_cast<float>(std::clamp(intensity, 1, 99) - 1) / 98.0f;
	const float step = std::lerp(std::min(0.65f / longest, 0.03f), 0.03f, std::pow(level, 2.4f));
	const float scale = std::min(1.0f, std::max(1.7f / step, 96.0f) / longest);
	return {std::max(1u, static_cast<uint32_t>(std::round(width * scale))),
		std::max(1u, static_cast<uint32_t>(std::round(height * scale))), step};
}

} // namespace censor
