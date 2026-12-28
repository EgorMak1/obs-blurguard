#include "detector.hpp"

#include <Windows.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "psapi.lib")

namespace {

using Micros = std::chrono::duration<double, std::micro>;
using Clock = std::chrono::steady_clock;
using Microsoft::WRL::ComPtr;

struct Memory {
	std::uint64_t workingSet = 0;
	std::uint64_t privateBytes = 0;
	std::uint64_t localVideoBytes = 0;
	bool hasVideoUsage = false;
};

ComPtr<IDXGIAdapter3> highPerformanceAdapter()
{
	ComPtr<IDXGIFactory6> factory;
	ComPtr<IDXGIAdapter3> adapter;
	if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
						   IID_PPV_ARGS(&adapter));
	return adapter;
}

Memory sampleMemory(IDXGIAdapter3 *adapter)
{
	Memory sample;
	PROCESS_MEMORY_COUNTERS_EX counters{};
	if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
				 sizeof(counters))) {
		sample.workingSet = counters.WorkingSetSize;
		sample.privateBytes = counters.PrivateUsage;
	}
	DXGI_QUERY_VIDEO_MEMORY_INFO info{};
	if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
		sample.localVideoBytes = info.CurrentUsage;
		sample.hasVideoUsage = true;
	}
	return sample;
}

void printMemory(const char *label, Memory memory)
{
	constexpr double mib = 1024.0 * 1024.0;
	std::cout << label << " working_set_mib=" << memory.workingSet / mib
		  << " private_mib=" << memory.privateBytes / mib;
	if (memory.hasVideoUsage)
		std::cout << " local_video_mib=" << memory.localVideoBytes / mib;
	std::cout << '\n';
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
	if (argc < 2 || argc > 4) {
		std::cerr << "Usage: benchmark-detector <weights.onnx> [seconds] [640m|320n]\n";
		return 2;
	}

	try {
		const int seconds = argc > 2 ? std::stoi(argv[2]) : 30;
		if (seconds < 1 || seconds > 600)
			throw std::runtime_error("Duration must be between 1 and 600 seconds");

		using Model = censor::Detector::Model;
		const auto model = argc > 3 && std::wstring_view(argv[3]) == L"320n" ? Model::fast : Model::detail;
		const std::size_t side = censor::Detector::side(model);
		const std::size_t plane = side * side;
		std::vector<float> input(3 * plane);
		std::vector<double> timings;
		timings.reserve(seconds * 240);
		for (std::size_t y = 0; y < side * 3 / 4; ++y) {
			for (std::size_t x = 0; x < side; ++x) {
				const auto pixel = y * side + x;
				input[pixel] = static_cast<float>((x / 20) % 8) / 7.0f;
				input[plane + pixel] = static_cast<float>((y / 20) % 8) / 7.0f;
				input[2 * plane + pixel] = 0.25f;
			}
		}

		const auto adapter = highPerformanceAdapter();
		if (adapter) {
			DXGI_ADAPTER_DESC2 desc{};
			if (SUCCEEDED(adapter->GetDesc2(&desc)))
				std::wcout << L"dxgi_high_performance_adapter=" << desc.Description << L'\n';
		}
		std::cout << std::fixed << std::setprecision(2);
		printMemory("before_session", sampleMemory(adapter.Get()));
		censor::Detector detector(argv[1], model);
		const auto assignment = detector.graphAssignment();
		std::cout << "input_size=" << side << " directml_nodes=" << assignment.directmlNodes
			  << " other_nodes=" << assignment.otherNodes << '\n';

		for (int warmup = 0; warmup < 10; ++warmup) {
			if (detector.classify(input.data()) == censor::Decision::failed)
				throw std::runtime_error("Inference failed during warmup");
		}
		printMemory("after_warmup", sampleMemory(adapter.Get()));

		std::size_t blocked = 0;
		const auto start = Clock::now();
		while (Clock::now() - start < std::chrono::seconds(seconds)) {
			const auto frame = timings.size();
			for (std::size_t bit = 0; bit < 24; ++bit)
				input[2 * plane + bit] = ((frame >> bit) & 1u) ? 0.75f : 0.25f;
			const auto begun = Clock::now();
			const auto decision = detector.classify(input.data());
			timings.push_back(Micros(Clock::now() - begun).count() / 1000.0);
			if (decision == censor::Decision::blocked)
				++blocked;
			else if (decision != censor::Decision::clean)
				throw std::runtime_error("Inference returned no valid decision");
		}
		const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
		printMemory("after_run", sampleMemory(adapter.Get()));

		std::sort(timings.begin(), timings.end());
		const double average = std::accumulate(timings.begin(), timings.end(), 0.0) / timings.size();
		const auto overBudget = timings.end() - std::upper_bound(timings.begin(), timings.end(), 1000.0 / 60);
		std::cout << "evaluated=" << timings.size() << " blocked=" << blocked
			  << " fps=" << timings.size() / elapsed << " mean_ms=" << average
			  << " p95_ms=" << timings[(timings.size() - 1) * 95 / 100]
			  << " max_ms=" << timings.back() << " over_16_67_ms_percent="
			  << 100.0 * overBudget / timings.size() << '\n';
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
	return 0;
}
