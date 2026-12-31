#include "diagnostics-export.hpp"
#include <obs.h>
#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <format>
#include <fstream>
#include <memory>

namespace censor {
namespace {
using Data = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>;

std::string utf8(const wchar_t *value)
{
	char buffer[1024]{};
	return WideCharToMultiByte(CP_UTF8, 0, value, -1, buffer, sizeof(buffer), nullptr, nullptr) ? buffer : "";
}

void hardware(obs_data_t *root, const obs_video_info &video)
{
	obs_data_set_string(root, "blurguard", BG_VERSION);
	obs_data_set_string(root, "obs", obs_get_version_string());
	wchar_t cpu[256]{};
	DWORD bytes = sizeof(cpu);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
			 L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, cpu, &bytes) == ERROR_SUCCESS)
		obs_data_set_string(root, "cpu", utf8(cpu).c_str());
	wchar_t build[64]{};
	bytes = sizeof(build);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
			 L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build, &bytes) == ERROR_SUCCESS) {
		const auto number = _wtoi(build);
		obs_data_set_string(root, "windows_build", utf8(build).c_str());
		if (number >= 10240)
			obs_data_set_string(root, "windows", number >= 22000 ? "Windows 11" : "Windows 10");
	}
	MEMORYSTATUSEX memory{};
	memory.dwLength = sizeof(memory);
	if (GlobalMemoryStatusEx(&memory))
		obs_data_set_int(root, "ram_bytes", memory.ullTotalPhys);
	if (video.output_width) {
		obs_data_set_int(root, "width", video.output_width);
		obs_data_set_int(root, "height", video.output_height);
		if (video.fps_den)
			obs_data_set_double(root, "fps", double(video.fps_num) / video.fps_den);
	}
	Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
	Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
	DXGI_ADAPTER_DESC1 desc{};
	if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
	    SUCCEEDED(factory->EnumAdapters1(video.adapter, &adapter)) && SUCCEEDED(adapter->GetDesc1(&desc))) {
		obs_data_set_string(root, "gpu", utf8(desc.Description).c_str());
		obs_data_set_int(root, "vram_bytes", desc.DedicatedVideoMemory);
		LARGE_INTEGER v{};
		if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v))) {
			auto driver = std::format("{}.{}.{}.{}", HIWORD(v.HighPart), LOWORD(v.HighPart),
						  HIWORD(v.LowPart), LOWORD(v.LowPart));
			obs_data_set_string(root, "driver", driver.c_str());
		}
	}
}

// Use Windows' ZIP writer with fixed relative inputs and no shell or inherited handles.
bool archive(const std::filesystem::path &folder, const std::string &stamp)
{
	wchar_t system[MAX_PATH]{};
	const auto length = GetSystemDirectoryW(system, MAX_PATH);
	if (!length || length >= MAX_PATH) return false;
	const auto exe = std::filesystem::path(system) / L"tar.exe";
	wchar_t command[] = L"tar.exe -a -cf pending.zip performance.csv events.csv summary.json report.md";
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(exe.c_str(), command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
			    folder.c_str(), &startup, &process))
		return false;
	CloseHandle(process.hThread);
	DWORD code = 1;
	if (WaitForSingleObject(process.hProcess, 120000) == WAIT_OBJECT_0)
		GetExitCodeProcess(process.hProcess, &code);
	else
		TerminateProcess(process.hProcess, 1);
	CloseHandle(process.hProcess);
	if (code != 0) return false;
	std::filesystem::rename(folder / "pending.zip", folder / ("BlurGuard-Diagnostics-" + stamp + ".zip"));
	return true;
}

void range(obs_data_t *root, const char *name, const Range &values)
{
	if (!values.first) return;
	Data data(obs_data_create(), obs_data_release);
	obs_data_set_double(data.get(), "first", *values.first);
	obs_data_set_double(data.get(), "last", *values.last);
	obs_data_set_double(data.get(), "peak", *values.peak);
	obs_data_set_double(data.get(), "change", *values.last - *values.first);
	obs_data_set_obj(root, name, data.get());
}
} // namespace

void SessionReport::observe(const DiagnosticEvent &event)
{
	switch (event.kind) {
	case DiagnosticKind::settings:
		if (settings.size() < 128 || settings.contains(event.source))
			settings[event.source] = event;
		else
			++settingsDropped;
		break;
	case DiagnosticKind::bufferFormat:
		sawBgra |= event.value == 1;
		sawNv12 |= event.value == 2;
		break;
	case DiagnosticKind::analysisTime:
		analysisNs += double(event.value);
		longestNs = std::max(longestNs, double(event.value));
		break;
	case DiagnosticKind::result: blocked += event.value == unsigned(Decision::blocked); break;
	case DiagnosticKind::output:
		blurred += event.value == 1;
		black += event.value == 2;
		break;
	case DiagnosticKind::error: ++errors; break;
	default: break;
	}
}

bool SessionReport::save(bool limited) const
{
	Data data(obs_data_create(), obs_data_release);
	auto *root = data.get();
	hardware(root, video);
#ifdef BG_NV12_BUFFER
	constexpr const char *variant = "NV12";
	const char *actual = sawNv12 ? (sawBgra ? "NV12/BGRA8" : "NV12") : sawBgra ? "BGRA8" : "unobserved";
#else
	constexpr const char *variant = "BGRA";
	const char *actual = "BGRA8";
#endif
	obs_data_set_string(root, "buffer_variant", variant);
	obs_data_set_string(root, "buffer_format", actual);
	obs_data_set_bool(root, "limit_reached", limited);
	obs_data_set_int(root, "duration_ms", durationMs);
	obs_data_set_int(root, "output_frames", output);
	obs_data_set_int(root, "blurred_frames", blurred);
	obs_data_set_int(root, "black_frames", black);
	obs_data_set_int(root, "blocked_results", blocked);
	obs_data_set_int(root, "analyzed", analyzed);
	obs_data_set_int(root, "reused", reused);
	obs_data_set_int(root, "skipped", skipped);
	obs_data_set_int(root, "errors", errors);
	obs_data_set_int(root, "decision_deadlines_missed", missed);
	obs_data_set_int(root, "emergency_blackouts", emergency);
	obs_data_set_int(root, "lost_events", lost);
	obs_data_set_int(root, "lost_samples", lostSamples);
	obs_data_set_int(root, "omitted_settings", settingsDropped);
	if (analyzed) {
		obs_data_set_double(root, "analysis_mean_ms", analysisNs / analyzed / 1e6);
		obs_data_set_double(root, "analysis_max_ms", longestNs / 1e6);
	}
	range(root, "obs_ram_bytes", ram);
	range(root, "obs_private_bytes", privateMemory);
	range(root, "obs_vram_bytes", vram);
	range(root, "obs_cpu_percent", cpu);
	range(root, "busiest_gpu_engine_percent", gpu);
	Data filters(obs_data_create(), obs_data_release);
	std::ofstream md(folder / "report.md", std::ios::binary);
	md << "# BlurGuard " BG_VERSION "\n\nOBS " << obs_get_version_string() << " · "
	   << durationMs / 1000. << " с · " << output << " выходных кадров.\n\n"
	   << "- Сборка — " << variant << ", формат буфера — " << actual << ".\n"
	   << "- Анализы — " << analyzed << ", повторы — " << reused << ", пропуски — " << skipped << ".\n"
	   << "- Положительные решения детектора — " << blocked << ", размытые кадры — " << blurred
	   << ", чёрные кадры — " << black << ".\n"
	   << "- Ошибки — " << errors << ", нарушения срока — " << missed << ", аварийные закрытия — " << emergency << ".\n"
	   << "- Потеряно событий — " << lost << ", замеров — " << lostSamples << ", настроек — " << settingsDropped << ".\n";
	if (limited) md << "- Сбор остановлен из-за ограничения размера или свободного места.\n";
	if (analyzed) md << "- Анализ в среднем — " << analysisNs / analyzed / 1e6 << " мс, максимум — " << longestNs / 1e6 << " мс.\n";
	for (const auto *r : {&ram, &vram})
		if (r->first) md << "- " << (r == &ram ? "RAM" : "VRAM") << " OBS, МиБ — "
			<< *r->first / 1048576 << " → " << *r->last / 1048576 << ", пик " << *r->peak / 1048576 << ".\n";
	for (const auto &[id, event] : settings) {
		Data info(obs_data_create(), obs_data_release);
		const auto v = event.value;
		const auto model = ((v >> 16) & 65535) == 320 ? "320n" : "640m";
		const auto mode = v >> 40;
		obs_data_set_string(info.get(), "model", model);
		obs_data_set_int(info.get(), "mode", mode);
		obs_data_set_int(info.get(), "delay_ms", mode == 0 ? 2000 : 0);
		obs_data_set_int(info.get(), "blur_percent", (v >> 32) & 255);
		obs_data_set_int(info.get(), "sensitivity", v & 255);
		obs_data_set_bool(info.get(), "hide_male_breast", (v & 256) != 0);
		obs_data_set_int(info.get(), "lead_ms", event.detail >> 16);
		obs_data_set_int(info.get(), "hold_ms", event.detail & 65535);
		obs_data_set_obj(filters.get(), std::to_string(id).c_str(), info.get());
		md << "- Источник " << id << " · NudeNet " << model << " · "
		   << (mode == 0 ? "авто" : mode == 1 ? "ручной" : "переход") << " · размытие "
		   << ((v >> 32) & 255) << "% · чувствительность " << (v & 255) << ".\n";
	}
	obs_data_set_obj(root, "last_settings", filters.get());
	md << "\nОтсутствие срабатываний не исключает пропусков. Для оценки точности нужна разметка материала.\n";
	md.close();
	std::ofstream json(folder / "summary.json", std::ios::binary);
	json << obs_data_get_json(root);
	json.close();
	return md.good() && json.good() && archive(folder, stamp);
}

} // namespace censor
