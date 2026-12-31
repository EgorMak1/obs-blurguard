#include "nv12-buffer.hpp"

#include <obs.h>
#include <d3d11.h>
#include <array>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr uint32_t side = 16;
struct Bgra {
	uint8_t b, g, r, a;
};

int check(const char *shader)
{
	using namespace censor;
	if (!gs_nv12_available())
		return 77;
	if (nv12SizeSupported(15, 16) || nv12SizeSupported(16, 15) || nv12SizeSupported(0, 0))
		return 1;

	constexpr Bgra colors[] = {{0, 0, 0, 255}, {255, 255, 255, 255}, {19, 89, 222, 255}, {198, 71, 41, 255}};
	std::array<Bgra, side * side> pixels{};
	for (uint32_t y = 0; y < side; ++y)
		for (uint32_t x = 0; x < side; ++x)
			pixels[y * side + x] = colors[(y >= side / 2) * 2 + (x >= side / 2)];

	const auto *data = reinterpret_cast<const uint8_t *>(pixels.data());
	Nv12Frame::Release release;
	std::unique_ptr<gs_texture_t, Nv12Frame::Release> original(gs_texture_create(side, side, GS_BGRA, 1, &data, 0), release);
	Nv12Frame frame;
	Nv12Buffer converter;
	if (!converter.encode(original.get(), frame, shader))
		return 2;
	auto *surface = static_cast<ID3D11Texture2D *>(gs_texture_get_obj(frame.y.get()));
	if (!surface || surface != gs_texture_get_obj(frame.uv.get()))
		return 3;
	D3D11_TEXTURE2D_DESC desc{};
	surface->GetDesc(&desc);
	if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != side || desc.Height != side)
		return 4;

	std::unique_ptr<gs_stagesurf_t, decltype(&gs_stagesurface_destroy)> staging(
		gs_stagesurface_create(side, side, GS_BGRA), gs_stagesurface_destroy);
	auto *decoded = converter.decode(frame);
	if (!decoded || !staging)
		return 5;

	gs_stage_texture(staging.get(), decoded);
	uint8_t *mapped{};
	uint32_t pitch{};
	if (!gs_stagesurface_map(staging.get(), &mapped, &pitch))
		return 6;
	bool match = true;
	for (unsigned i = 0; i < 4; ++i) {
		const auto x = (i % 2) * 8 + 4;
		const auto y = (i / 2) * 8 + 4;
		const auto pixel = reinterpret_cast<const Bgra *>(mapped + y * pitch)[x];
		const auto &expected = colors[i];
		const bool closeEnough = std::abs(int(pixel.r) - expected.r) <= 3 && std::abs(int(pixel.g) - expected.g) <= 3 &&
			std::abs(int(pixel.b) - expected.b) <= 3 && pixel.a == 255;
		if (!closeEnough)
			std::fprintf(stderr, "Patch %u: expected %u,%u,%u,%u, got %u,%u,%u,%u\n", i,
				     expected.r, expected.g, expected.b, expected.a, pixel.r, pixel.g, pixel.b, pixel.a);
		match &= closeEnough;
	}
	gs_stagesurface_unmap(staging.get());
	return match ? 0 : 7;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2 || !obs_startup("en-US", nullptr, nullptr))
		return 1;
	obs_video_info video{};
	video.graphics_module = "./libobs-d3d11.dll";
	video.fps_num = 60;
	video.fps_den = 1;
	video.base_width = video.base_height = video.output_width = video.output_height = 32;
	video.output_format = VIDEO_FORMAT_BGRA;
	video.colorspace = VIDEO_CS_709;
	video.range = VIDEO_RANGE_FULL;
	if (obs_reset_video(&video) != OBS_VIDEO_SUCCESS) {
		obs_shutdown();
		return 1;
	}
	obs_enter_graphics();
	const int result = check(argv[1]);
	obs_leave_graphics();
	obs_shutdown();
	if (result)
		std::fprintf(stderr, "NV12 GPU probe result: %d\n", result);
	return result;
}
