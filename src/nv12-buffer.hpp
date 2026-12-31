#pragma once

#include <graphics/graphics.h>
#include <memory>

namespace censor {

struct Nv12Frame {
	struct Release {
		void operator()(gs_texture_t *texture) const { gs_texture_destroy(texture); }
	};
	std::unique_ptr<gs_texture_t, Release> y, uv;

	explicit operator bool() const { return y && uv; }
};

inline bool nv12SizeSupported(uint32_t width, uint32_t height)
{
	return width && height && !(width % 2) && !(height % 2);
}

// Call in the OBS graphics context. Only an opaque SDR capture is eligible.
class Nv12Buffer {
public:
	~Nv12Buffer()
	{
		gs_texrender_destroy(decoded_);
		gs_effect_destroy(effect_);
	}

	bool ready(const char *path)
	{
		return load(path) && gs_effect_get_technique(effect_, "Luma") &&
			gs_effect_get_technique(effect_, "Chroma") && gs_effect_get_technique(effect_, "Restore");
	}

	bool encode(gs_texture_t *original, Nv12Frame &frame, const char *path)
	{
		if (!original || gs_texture_get_color_format(original) != GS_BGRA || !load(path))
			return false;
		const auto w = gs_texture_get_width(original);
		const auto h = gs_texture_get_height(original);
		if (!nv12SizeSupported(w, h))
			return false;
		if (!frame) {
			gs_texture_t *y = nullptr, *uv = nullptr;
			if (!gs_texture_create_nv12(&y, &uv, w, h, GS_RENDER_TARGET))
				return false;
			frame.y.reset(y);
			frame.uv.reset(uv);
		}
		if (!frame || gs_texture_get_width(frame.y.get()) != w || gs_texture_get_height(frame.y.get()) != h)
			return false;

		auto *target = gs_get_render_target();
		auto *stencil = gs_get_zstencil_target();
		const auto space = gs_get_color_space();
		gs_viewport_push();
		gs_projection_push();
		gs_matrix_push();
		gs_matrix_identity();
		const bool linear = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(false);
		gs_blend_state_push();
		gs_enable_blending(false);
		const bool ok = encodePlane(original, frame.y.get(), "Luma") &&
				encodePlane(original, frame.uv.get(), "Chroma");
		gs_set_render_target_with_color_space(target, stencil, space);
		gs_blend_state_pop();
		gs_enable_framebuffer_srgb(linear);
		gs_matrix_pop();
		gs_projection_pop();
		gs_viewport_pop();
		return ok;
	}

	gs_texture_t *decode(const Nv12Frame &frame)
	{
		if (!frame || !effect_)
			return nullptr;
		if (!decoded_)
			decoded_ = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
		if (!decoded_)
			return nullptr;
		const auto w = gs_texture_get_width(frame.y.get());
		const auto h = gs_texture_get_height(frame.y.get());
		gs_texrender_reset(decoded_);
		if (!gs_texrender_begin_with_color_space(decoded_, w, h, GS_CS_SRGB))
			return nullptr;
		gs_ortho(0.f, float(w), 0.f, float(h), -100.f, 100.f);
		const auto linear = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(false);
		gs_blend_state_push();
		gs_enable_blending(false);
		gs_effect_set_texture(luma_, frame.y.get());
		gs_effect_set_texture(chroma_, frame.uv.get());
		const bool ok = draw(frame.y.get(), w, h, "Restore");
		gs_blend_state_pop();
		gs_enable_framebuffer_srgb(linear);
		gs_texrender_end(decoded_);
		return ok ? gs_texrender_get_texture(decoded_) : nullptr;
	}

	void releaseDecoded()
	{
		gs_texrender_destroy(decoded_);
		decoded_ = nullptr;
	}

private:
	bool load(const char *path)
	{
		if (!effect_ && path) {
			effect_ = gs_effect_create_from_file(path, nullptr);
			if (effect_) {
				input_ = gs_effect_get_param_by_name(effect_, "original");
				luma_ = gs_effect_get_param_by_name(effect_, "luma_plane");
				chroma_ = gs_effect_get_param_by_name(effect_, "chroma_plane");
			}
		}
		return input_ && luma_ && chroma_;
	}

	bool encodePlane(gs_texture_t *original, gs_texture_t *plane, const char *technique)
	{
		const auto w = gs_texture_get_width(plane);
		const auto h = gs_texture_get_height(plane);
		gs_set_render_target(plane, nullptr);
		gs_set_viewport(0, 0, int(w), int(h));
		gs_ortho(0.f, float(w), 0.f, float(h), -100.f, 100.f);
		gs_effect_set_texture(input_, original);
		return draw(original, w, h, technique);
	}

	bool draw(gs_texture_t *texture, uint32_t width, uint32_t height, const char *technique)
	{
		bool drawn = false;
		while (gs_effect_loop(effect_, technique)) {
			gs_draw_sprite(texture, 0, width, height);
			drawn = true;
		}
		return drawn;
	}

	gs_effect_t *effect_{};
	gs_texrender_t *decoded_{};
	gs_eparam_t *input_{}, *luma_{}, *chroma_{};
};

} // namespace censor
