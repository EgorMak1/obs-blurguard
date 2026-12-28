#pragma once

#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace censor {

inline constexpr std::uint64_t delayNs = 2'000'000'000;
inline constexpr std::uint64_t leadNs = 1'000'000'000;
inline constexpr std::uint64_t holdNs = 2'000'000'000;
inline constexpr std::uint64_t maximumLatenessNs = 50'000'000;
inline constexpr std::size_t frameCapacity = 144;

enum class Decision { pending, clean, blocked, failed, overloaded };
enum class BlockReason { warming, manual, awaiting, unavailable, overloaded, detected, lead, hold, clear, stale };

struct FrameId {
	std::uint64_t session{};
	std::uint64_t sequence{};
	bool operator==(const FrameId &) const = default;
};

struct Frame {
	FrameId id;
	std::uint64_t timestamp;
	std::size_t slot;
};

struct Detection {
	const char *label{}; // Static model label, independent of the inference session.
	float score{};
};

struct Selection {
	std::optional<Frame> frame;
	BlockReason reason;
	Detection detection{};
	bool verified{};
};

// Access from the render thread. A texture has the same lifetime as its ring entry.
class Timeline {
public:
	void setIntervals(std::uint64_t lead, std::uint64_t hold)
	{
		lead_ = std::min(lead, delayNs);
		hold_ = hold;
	}

	void reset()
	{
		++session_;
		latest_ = 0;
		consumed_ = 0;
		holdUntil_.reset();
		lastOutput_.reset();
		overflow_ = false;
	}

	Frame push(std::uint64_t timestamp)
	{
		if (latest_ && timestamp < entry(latest_).frame.timestamp)
			reset();
		if (latest_ - consumed_ >= frameCapacity - 1) {
			// A frame would be evicted before its decision could be applied.
			reset();
			overflow_ = true;
		}
		const auto sequence = ++latest_;
		const Frame frame{{session_, sequence}, timestamp, slot(sequence)};
		entry(sequence) = {frame, Decision::pending};
		return frame;
	}

	bool resolve(FrameId id, Decision decision, std::uint64_t completed = 0, Detection detection = {})
	{
		if (id.session != session_ || !id.sequence || id.sequence > latest_ ||
		    latest_ - id.sequence >= frameCapacity || decision == Decision::pending)
			return false;
		auto &item = entry(id.sequence);
		if (item.decision != Decision::pending)
			return false;
		if (decision == Decision::blocked)
			return detect(item.frame, detection);
		if (id.sequence <= consumed_ || (completed > item.frame.timestamp &&
		    completed - item.frame.timestamp > delayNs))
			return false;
		item.decision = decision;
		return true;
	}

	// The worker carries the original frame token even after its texture slot is reused.
	bool detect(Frame frame, Detection detection)
	{
		const auto id = frame.id;
		if (id.session != session_ || !id.sequence || id.sequence > latest_)
			return false;
		if (latest_ - id.sequence < frameCapacity) {
			auto &item = entry(id.sequence);
			if (item.frame.timestamp != frame.timestamp || item.decision != Decision::pending)
				return false;
			item.decision = Decision::blocked;
			item.detection = detection;
		}
		const auto start = frame.timestamp > lead_ ? frame.timestamp - lead_ : 0;
		const auto end = frame.timestamp + hold_;
		if (lastOutput_ && *lastOutput_ >= start)
			++partialLead_;
		if (id.sequence <= consumed_ && (!lastOutput_ || *lastOutput_ <= end))
			extendHold(frame.timestamp);
		return true;
	}

	std::uint64_t partialLeadCount() const { return partialLead_; }

	Selection select(std::uint64_t now, bool manual)
	{
		while (consumed_ < latest_) {
			const auto &next = entry(consumed_ + 1);
			if (now < next.frame.timestamp || now - next.frame.timestamp < delayNs)
				break;
			++consumed_;
			overflow_ = false;
			if (next.decision == Decision::blocked)
				extendHold(next.frame.timestamp);
		}
		if (!consumed_)
			return {{}, manual ? BlockReason::manual : overflow_ ? BlockReason::stale : BlockReason::warming};
		const auto &item = entry(consumed_);
		if (now < item.frame.timestamp || now - item.frame.timestamp >= delayNs + maximumLatenessNs)
			return {{}, BlockReason::stale};
		lastOutput_ = item.frame.timestamp;
		if (manual)
			return {item.frame, BlockReason::manual};
		if (item.decision == Decision::blocked)
			return {item.frame, BlockReason::detected, item.detection, true};
		if (holdUntil_ && item.frame.timestamp <= *holdUntil_)
			return {item.frame, BlockReason::hold, {}, item.decision == Decision::clean};
		for (auto sequence = consumed_ + 1; sequence <= latest_; ++sequence) {
			const auto &future = entry(sequence);
			if (future.frame.timestamp - item.frame.timestamp > lead_)
				break;
			if (future.decision == Decision::blocked)
				return {item.frame, BlockReason::lead, {}, item.decision == Decision::clean};
		}
		if (item.decision == Decision::pending)
			return {item.frame, BlockReason::awaiting};
		if (item.decision == Decision::failed)
			return {item.frame, BlockReason::unavailable};
		if (item.decision == Decision::overloaded)
			return {item.frame, BlockReason::overloaded};
		return {item.frame, BlockReason::clear, {}, true};
	}

private:
	struct Entry {
		Frame frame;
		Decision decision;
		Detection detection{};
	};

	static constexpr std::size_t slot(std::uint64_t sequence)
	{
		return static_cast<std::size_t>((sequence - 1) % frameCapacity);
	}

	Entry &entry(std::uint64_t sequence) { return ring_[slot(sequence)]; }

	void extendHold(std::uint64_t detected)
	{
		holdUntil_ = std::max(holdUntil_.value_or(0), detected + hold_);
	}

	std::array<Entry, frameCapacity> ring_{};
	std::uint64_t session_{1};
	std::uint64_t latest_{};
	std::uint64_t consumed_{};
	std::optional<std::uint64_t> holdUntil_;
	std::optional<std::uint64_t> lastOutput_;
	std::uint64_t partialLead_{};
	std::uint64_t lead_{leadNs};
	std::uint64_t hold_{holdNs};
	bool overflow_{};
};

} // namespace censor
