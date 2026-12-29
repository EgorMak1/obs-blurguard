#pragma once

#include <cstdint>
#include <optional>

namespace censor {

class ResourceIdle {
public:
	static constexpr uint64_t graceNs = 10'000'000'000;

	bool shouldRelease(uint64_t now, bool enabled, bool inUse)
	{
		if (!enabled) {
			hiddenSince_.reset();
			return true;
		}
		if (inUse) {
			hiddenSince_.reset();
			return false;
		}
		if (!hiddenSince_ || now < *hiddenSince_)
			hiddenSince_ = now;
		return now - *hiddenSince_ >= graceNs;
	}

private:
	std::optional<uint64_t> hiddenSince_;
};

} // namespace censor
