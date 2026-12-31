#pragma once

#include "timeline.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>

namespace censor {

class Detector {
public:
	static constexpr bool hideMaleByDefault = false;
	static constexpr bool blocksClass(std::size_t label, bool hideMale = hideMaleByDefault)
	{
		return label == 2 || label == 3 || label == 4 || (label == 5 && hideMale) ||
		       label == 6 || label == 14;
	}
	enum class Model { detail, fast };
	static constexpr int side(Model model) { return model == Model::fast ? 320 : 640; }

	struct GraphAssignment {
		std::size_t directmlNodes = 0;
		std::size_t otherNodes = 0;
	};

	explicit Detector(const std::filesystem::path &path, Model model = Model::detail);
	~Detector();

	// Input is a contiguous square RGB float32 tensor in NCHW order, range [0,1].
	// Call from a single inference worker.
	Decision classify(const float *rgbChw, Detection *hit = nullptr, float threshold = 0.25f,
			  bool hideMaleBreast = hideMaleByDefault);
	GraphAssignment graphAssignment() const noexcept;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace censor
