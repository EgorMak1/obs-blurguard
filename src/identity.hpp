#pragma once

#include <cstddef>
#include <cstring>

namespace censor {

inline bool identicalBgra(const void *first, size_t firstPitch, const void *second, size_t secondPitch,
			  size_t width, size_t height)
{
	const size_t bytes = width * 4;
	if (!first || !second || !width || !height || firstPitch < bytes || secondPitch < bytes)
		return false;
	const auto *a = static_cast<const unsigned char *>(first);
	const auto *b = static_cast<const unsigned char *>(second);
	if (firstPitch == bytes && secondPitch == bytes)
		return std::memcmp(a, b, height * bytes) == 0;
	for (size_t y = 0; y < height; ++y) {
		if (std::memcmp(a + y * firstPitch, b + y * secondPitch, bytes) != 0)
			return false;
	}
	return true;
}

} // namespace censor
