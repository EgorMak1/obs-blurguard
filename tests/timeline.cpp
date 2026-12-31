#include "timeline.hpp"
#include "identity.hpp"
#include "blur-scale.hpp"
#include "resource-idle.hpp"
#include "global-hotkeys.hpp"

#include <cstdlib>
#include <iostream>

namespace {
using namespace censor;
constexpr std::uint64_t interval = 1'000'000'000 / 60;

void check(bool condition, const char *description)
{
	if (!condition) {
		std::cerr << description << '\n';
		std::exit(1);
	}
}

void delay_and_manual()
{
	Timeline timeline;
	const auto first = timeline.push(0);
	const auto second = timeline.push(interval);
	check(timeline.resolve(first.id, Decision::clean), "accept first clean result");
	check(timeline.resolve(second.id, Decision::clean), "accept second clean result");
	check(!timeline.resolve(first.id, Decision::blocked), "reject duplicate result");
	check(timeline.select(delayNs - 1, false).reason == BlockReason::warming, "no early video");
	check(timeline.select(delayNs, false).frame->id == first.id, "first frame at exactly 2 seconds");
	check(timeline.select(delayNs + interval - 1, true).reason == BlockReason::manual, "manual applies immediately");
	check(timeline.select(delayNs + interval, false).frame->id == second.id, "return to auto");
	check(timeline.select(delayNs + interval + maximumLatenessNs, false).reason == BlockReason::stale,
	      "old output is never frozen indefinitely");
}

void detection_and_hold(std::uint64_t fps, bool secondHit)
{
	Timeline timeline;
	const auto end = secondHit ? 14 * fps : 12 * fps;
	for (std::uint64_t i = 0; i <= end + 2 * fps + 1; ++i) {
		const auto now = i * 1'000'000'000 / fps;
		const auto frame = timeline.push(now);
		const bool hit = i == 10 * fps || (secondHit && i == 12 * fps);
		check(timeline.resolve(frame.id, hit ? Decision::blocked : Decision::clean, now, {"class", 0.5f}),
		      "receive detection before selecting output for this tick");
		const auto selection = timeline.select(now, false);
		if (i < 2 * fps)
			continue;
		const auto output = i - 2 * fps;
		check(selection.frame && selection.frame->id.sequence == output + 1, "output has the delayed frame");
		const bool expected = output >= 9 * fps && output <= end;
		check((selection.reason != BlockReason::clear) == expected, "inclusive blur interval at 30/60 FPS");
		if (output == 9 * fps)
			check(selection.reason == BlockReason::lead, "blur starts before detection");
		if (output == 10 * fps)
			check(selection.reason == BlockReason::detected && selection.detection.label, "report the hit");
	}
	check(timeline.partialLeadCount() == 0, "detections arrived before their lead windows");
}

void repeated_hits(std::uint64_t fps)
{
	Timeline timeline;
	for (std::uint64_t index = 0; index <= 12 * fps; ++index) {
		const auto now = index * 1'000'000'000 / fps;
		const auto frame = timeline.push(now);
		const bool duplicateHit = index >= 2 * fps && index <= 6 * fps;
		timeline.resolve(frame.id, duplicateHit ? Decision::blocked : Decision::clean, now);
		const auto output = timeline.select(now, index == 8 * fps);
		if (index < 2 * fps)
			continue;
		const bool covered = index >= 3 * fps && index <= 10 * fps;
		check((output.reason != BlockReason::clear) == covered, "each identical detection extends hold");
		if (index == 8 * fps)
			check(output.reason == BlockReason::manual, "manual overrides active interval");
		if (index == 8 * fps + 1)
			check(output.reason == BlockReason::hold, "release restores interval");
	}
}

void late_detection_after_reuse_of_texture_slot()
{
	Timeline timeline;
	Frame delayed{};
	for (std::uint64_t i = 0; i <= 301; ++i) {
		const auto now = i * 1'000'000'000 / 60;
		const auto frame = timeline.push(now);
		if (i == 60)
			delayed = frame;
		else
			timeline.resolve(frame.id, Decision::clean, now);
		if (i == 204)
			check(timeline.detect(delayed, {}), "late detection survives texture slot reuse");
		const auto selection = timeline.select(now, false);
		if (i >= 204 && i <= 300)
			check(selection.reason == BlockReason::hold, "late detection covers remaining interval");
		if (i == 301)
			check(selection.reason == BlockReason::clear, "late detection hold expires");
		if (i == 204)
			check(timeline.partialLeadCount() == 1, "late lead is counted once");
	}
	timeline.reset();
	check(!timeline.detect(delayed, {}), "model or capture switch rejects late detections");
}

void missing_late_and_reset()
{
	Timeline timeline;
	const auto first = timeline.push(0);
	const auto second = timeline.push(interval);
	const auto third = timeline.push(2 * interval);
	check(timeline.resolve(third.id, Decision::failed), "failed analysis recorded");
	check(!timeline.resolve(second.id, Decision::clean, interval + delayNs + 1), "deadline enforced before selection");
	check(timeline.select(delayNs, false).reason == BlockReason::awaiting, "missing result closes image");
	check(!timeline.resolve(first.id, Decision::clean), "late result cannot reopen expired image");
	check(timeline.select(delayNs + interval, false).reason == BlockReason::awaiting, "late result stays black");
	check(timeline.select(delayNs + 2 * interval, false).reason == BlockReason::unavailable, "failed analysis closes image");
	timeline.reset();
	const auto replacement = timeline.push(delayNs);
	check(replacement.id.sequence == first.id.sequence && replacement.id.session != first.id.session,
	      "sequence reuse requires a different session");
	check(!timeline.resolve(first.id, Decision::clean), "reject previous session");
	check(timeline.select(2 * delayNs - 1, false).reason == BlockReason::warming, "new session warms again");
	check(timeline.select(2 * delayNs, false).reason == BlockReason::awaiting, "previous decision cannot leak");
}

void overload_and_wrap()
{
	Timeline timeline;
	const auto first = timeline.push(0);
	for (std::uint64_t i = 1; i < frameCapacity; ++i)
		timeline.push(i);
	check(timeline.select(delayNs, false).reason == BlockReason::stale, "saturated future buffer stays covered");
	check(!timeline.resolve(first.id, Decision::clean), "evicted session does not get a decision");
	timeline.reset();
	for (std::uint64_t i = 0; i < frameCapacity * 4; ++i) {
		const auto frame = timeline.push(i * interval);
		check(frame.slot < frameCapacity, "bounded texture index");
		check(timeline.resolve(frame.id, Decision::clean), "steady-state result");
		const auto selection = timeline.select(i * interval, false);
		if (i >= 121)
			check(selection.frame && selection.frame->id.sequence == i + 1 - 121, "ring wraps at 60 fps");
	}
}

void release_manual_after_reset()
{
	for (const auto decision : {Decision::pending, Decision::failed, Decision::overloaded,
				    Decision::blocked, Decision::clean}) {
		Timeline timeline;
		const auto previous = timeline.push(0);
		timeline.reset();
		const auto frame = timeline.push(interval);
		check(!timeline.resolve(previous.id, Decision::clean), "previous source cannot authorize the new frame");
		if (decision != Decision::pending)
			check(timeline.resolve(frame.id, decision), "resolve new source");
		const auto due = interval + delayNs;
		check(timeline.select(due - 1, true).reason == BlockReason::manual, "manual during warmup");
		check(timeline.select(due, true).reason == BlockReason::manual, "manual on first eligible frame");
		const auto released = timeline.select(due, false);
		check(released.frame && released.frame->id == frame.id, "same new frame after release");
		check((released.reason == BlockReason::clear) == (decision == Decision::clean),
		      "only a clean decision may show the raw frame after release");
	}
}

void configurable_intervals()
{
	Timeline timeline;
	timeline.setIntervals(0, 0);
	const auto first = timeline.push(0);
	const auto hit = timeline.push(interval);
	const auto third = timeline.push(2 * interval);
	timeline.resolve(first.id, Decision::clean);
	timeline.resolve(hit.id, Decision::blocked);
	timeline.resolve(third.id, Decision::clean);
	check(timeline.select(delayNs, false).reason == BlockReason::clear, "zero lead has no pre-roll");
	check(timeline.select(delayNs + interval, false).reason == BlockReason::detected, "zero hold protects hit");
	check(timeline.select(delayNs + 2 * interval, false).reason == BlockReason::clear, "zero hold releases next frame");
}
} // namespace

int main()
{
	std::array<unsigned char, 16> a{};
	std::array<unsigned char, 24> b{};
	b[8] = 1;
	check(identicalBgra(a.data(), 8, b.data(), 12, 2, 2), "ignore padding only");
	b[19] = 1;
	check(!identicalBgra(a.data(), 8, b.data(), 12, 2, 2), "detect the last changed byte");
	check(!identicalBgra(a.data(), 7, a.data(), 8, 2, 2), "invalid pitch");
	auto copy = a;
	copy[14] = 1;
	check(!identicalBgra(a.data(), 8, copy.data(), 8, 2, 2), "single color change");
	delay_and_manual();
	for (const auto fps : {30u, 60u}) {
		detection_and_hold(fps, true);
		detection_and_hold(fps, false);
		repeated_hits(fps);
	}
	late_detection_after_reuse_of_texture_slot();
	missing_late_and_reset();
	overload_and_wrap();
	release_manual_after_reset();
	configurable_intervals();
	auto previous = blurScale(1920, 1080, 1);
	check(previous.width == 1920 && previous.height == 1080, "weak blur retains full working resolution");
	for (int intensity = 2; intensity <= 99; ++intensity) {
		const auto next = blurScale(1920, 1080, intensity);
		check(next.step > previous.step && next.width <= previous.width && next.height <= previous.height,
		      "blur radius grows and resolution adapts monotonically");
		previous = next;
	}
	check(previous.width == 96 && previous.height == 54, "maximum blur retains the former working dimensions");
	ResourceIdle idle;
	constexpr auto grace = ResourceIdle::graceNs;
	static_assert(grace == 5'000'000'000);
	check(!idle.shouldRelease(0, true, false), "hidden source starts a grace period");
	check(!idle.shouldRelease(grace - 1, true, false), "hidden source retains resources before five seconds");
	check(!idle.shouldRelease(grace, true, true), "another view cancels release");
	check(!idle.shouldRelease(grace + 1, true, false), "a new grace period starts on the next hide");
	check(idle.shouldRelease(2 * grace + 1, true, false), "hidden source releases at five seconds");
	check(!idle.shouldRelease(2 * grace + 2, true, true), "visible source can resume");
	check(idle.shouldRelease(2 * grace + 3, false, true), "disabled filter releases without grace");
	check(wantsManualMode(false, true) && wantsManualMode(true, true), "global pause applies to all filters");
	check(!wantsManualMode(false, false) && wantsManualMode(true, false),
	      "resuming respects each saved mode");
	check(manualStrength(0) == 50 && manualStrength(25) == 25 && manualStrength(100) == 100,
	      "manual coverage uses fifty at zero and respects other strengths");
	std::cout << "Timeline checks passed\n";
}
