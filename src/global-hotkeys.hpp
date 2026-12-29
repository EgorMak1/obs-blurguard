#pragma once

#include <atomic>

namespace censor {

inline void toggle(std::atomic<bool> &value)
{
	bool previous = value.load();
	while (!value.compare_exchange_weak(previous, !previous)) {}
}

inline bool wantsManualMode(bool savedManual, bool analysisPaused)
{
	return savedManual || analysisPaused;
}

inline int manualStrength(int strength)
{
	return strength == 0 ? 50 : strength;
}

} // namespace censor
