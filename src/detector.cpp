#include "detector.hpp"

#include <onnxruntime_cxx_api.h>
#include <onnxruntime_session_options_config_keys.h>
#include <dml_provider_factory.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace censor {
namespace {

constexpr std::size_t coordinates = 4;
constexpr std::size_t classes = 18;
constexpr std::array<std::size_t, 6> blockedClasses{2, 3, 4, 5, 6, 14};
constexpr std::array<std::string_view, classes> classNames{
	"FEMALE_GENITALIA_COVERED",
	"FACE_FEMALE",
	"BUTTOCKS_EXPOSED",
	"FEMALE_BREAST_EXPOSED",
	"FEMALE_GENITALIA_EXPOSED",
	"MALE_BREAST_EXPOSED",
	"ANUS_EXPOSED",
	"FEET_EXPOSED",
	"BELLY_COVERED",
	"FEET_COVERED",
	"ARMPITS_COVERED",
	"ARMPITS_EXPOSED",
	"FACE_MALE",
	"BELLY_EXPOSED",
	"MALE_GENITALIA_EXPOSED",
	"ANUS_COVERED",
	"FEMALE_BREAST_COVERED",
	"BUTTOCKS_COVERED",
};

Ort::SessionOptions makeOptions(int edge)
{
	Ort::SessionOptions options;
	options.DisableMemPattern();
	options.SetExecutionMode(ORT_SEQUENTIAL);
	options.SetIntraOpNumThreads(1);
	options.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
	options.AddConfigEntry(kOrtSessionOptionsRecordEpGraphAssignmentInfo, "1");
	options.AddFreeDimensionOverrideByName("batch", 1);
	options.AddFreeDimensionOverrideByName("height", edge);
	options.AddFreeDimensionOverrideByName("width", edge);

	const void *providerApi = nullptr;
	Ort::ThrowOnError(Ort::GetApi().GetExecutionProviderApi("DML", ORT_API_VERSION, &providerApi));
	if (!providerApi)
		throw std::runtime_error("DirectML provider is unavailable");
	OrtDmlDeviceOptions deviceOptions{OrtDmlPerformancePreference::HighPerformance, OrtDmlDeviceFilter::Gpu};
	const auto *dml = static_cast<const OrtDmlApi *>(providerApi);
	Ort::ThrowOnError(dml->SessionOptionsAppendExecutionProvider_DML2(options, &deviceOptions));
	return options;
}

template<typename Shape>
bool hasShape(const Ort::TypeInfo &type, const Shape &expected, bool allowSymbolic)
{
	if (type.GetONNXType() != ONNX_TYPE_TENSOR)
		return false;
	const auto tensor = type.GetTensorTypeAndShapeInfo();
	const auto dimensions = tensor.GetShape();
	return tensor.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
	       std::ranges::equal(dimensions, expected, [allowSymbolic](int64_t actual, int64_t wanted) {
		       return actual == wanted || (allowSymbolic && actual == -1);
	       });
}

void checkModelMetadata(const Ort::Session &session, OrtAllocator *allocator, int edge)
{
	const auto metadata = session.GetModelMetadata();
	const auto size = metadata.LookupCustomMetadataMapAllocated("imgsz", allocator);
	const std::string modelEdge = std::to_string(edge);
	if (!size || size.get() != "[" + modelEdge + ", " + modelEdge + "]")
		throw std::runtime_error("Unexpected NudeNet training image size");

	// The distributed Ultralytics exports store class IDs as an ordered Python dict.
	const auto names = metadata.LookupCustomMetadataMapAllocated("names", allocator);
	std::string expected = "{";
	for (std::size_t label = 0; label < classNames.size(); ++label) {
		if (label != 0)
			expected += ", ";
		expected += std::to_string(label);
		expected += ": '";
		expected += classNames[label];
		expected += "'";
	}
	expected += "}";
	if (!names || names.get() != expected)
		throw std::runtime_error("Unexpected NudeNet class metadata");
}

Decision evaluate(const std::vector<float> &values, std::size_t anchors, Detection *hit,
		  float threshold, bool hideMaleBreast)
{
	for (std::size_t i = 0; i < coordinates * anchors; ++i) {
		if (!std::isfinite(values[i]))
			return Decision::failed;
	}
	for (std::size_t i = coordinates * anchors; i < values.size(); ++i) {
		if (!(values[i] >= 0.0f && values[i] <= 1.0f))
			return Decision::failed;
	}
	Detection strongest{};
	for (const auto label : blockedClasses) {
		if (!hideMaleBreast && label == 5)
			continue;
		const auto *scores = values.data() + (coordinates + label) * anchors;
		const auto score = *std::max_element(scores, scores + anchors);
		if (score >= threshold && score > strongest.score)
			strongest = {classNames[label].data(), score};
	}
	if (hit)
		*hit = strongest;
	return strongest.label ? Decision::blocked : Decision::clean;
}

} // namespace

struct Detector::Impl {
	explicit Impl(const std::filesystem::path &path, int edge)
		: inputShape{1, 3, edge, edge}, anchors(21 * (edge / 32) * (edge / 32)),
		  outputShape{1, coordinates + classes, static_cast<int64_t>(anchors)},
		  session(env.DisableTelemetryEvents(), path.c_str(), makeOptions(edge)),
		  outputData((coordinates + classes) * anchors),
		  output(Ort::Value::CreateTensor<float>(cpuMemory, outputData.data(), outputData.size(),
							 outputShape.data(), outputShape.size()))
	{
		if (session.GetInputCount() != 1 || session.GetOutputCount() != 1 ||
		    !hasShape(session.GetInputTypeInfo(0), inputShape, false) ||
		    !hasShape(session.GetOutputTypeInfo(0), outputShape, true))
			throw std::runtime_error("Unexpected NudeNet tensor shapes or types");

		Ort::AllocatorWithDefaultOptions allocator;
		inputName = session.GetInputNameAllocated(0, allocator).get();
		outputName = session.GetOutputNameAllocated(0, allocator).get();
		checkModelMetadata(session, allocator, edge);

		for (const auto &subgraph : session.GetEpGraphAssignmentInfo()) {
			auto &count = subgraph.GetEpName() == "DmlExecutionProvider" ? assignment.directmlNodes
											    : assignment.otherNodes;
			count += subgraph.GetNodes().size();
		}
		if (assignment.directmlNodes == 0)
			throw std::runtime_error("No NudeNet operators assigned to DirectML");
	}

	std::array<int64_t, 4> inputShape;
	std::size_t anchors;
	std::array<int64_t, 3> outputShape;
	Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "obs-censor"};
	Ort::Session session;
	Ort::MemoryInfo cpuMemory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
	std::vector<float> outputData;
	Ort::Value output;
	std::string inputName;
	std::string outputName;
	GraphAssignment assignment;
};

Detector::Detector(const std::filesystem::path &path, Model model) : impl_(std::make_unique<Impl>(path, side(model))) {}

Detector::~Detector() = default;

Decision Detector::classify(const float *rgbChw, Detection *hit, float threshold, bool hideMaleBreast)
{
	if (hit)
		*hit = {};
	if (!rgbChw)
		return Decision::failed;

	try {
		// ORT's tensor wrapper takes a writable pointer. Inference reads this input.
		const auto &inputShape = impl_->inputShape;
		const auto inputCount = static_cast<size_t>(3 * inputShape[2] * inputShape[3]);
		auto input = Ort::Value::CreateTensor<float>(impl_->cpuMemory, const_cast<float *>(rgbChw),
							    inputCount, inputShape.data(), inputShape.size());
		const char *inputName = impl_->inputName.c_str();
		const char *outputName = impl_->outputName.c_str();
		impl_->session.Run(Ort::RunOptions{nullptr}, &inputName, &input, 1, &outputName, &impl_->output,
				   1);
		return evaluate(impl_->outputData, impl_->anchors, hit, threshold, hideMaleBreast);
	} catch (const Ort::Exception &) {
		return Decision::failed;
	}
}

Detector::GraphAssignment Detector::graphAssignment() const noexcept
{
	return impl_->assignment;
}

} // namespace censor
