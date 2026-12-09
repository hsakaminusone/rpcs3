#include "MTLSamplerState.h"
#include "MTLInstrumentation.h"
#include "MTLResourceManager.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Utils/algorithm.hpp"
#include "Emu/RSX/rsx_methods.h"
#include "MTLFormats.h"

#include "util/fnv_hash.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace mtl
{
	MTL::SamplerAddressMode get_address_mode(rsx::texture_wrap_mode mode)
	{
		switch (mode)
		{
		case rsx::texture_wrap_mode::wrap:
			return MTL::SamplerAddressModeRepeat;
		case rsx::texture_wrap_mode::mirror:
			return MTL::SamplerAddressModeMirrorRepeat;
		case rsx::texture_wrap_mode::clamp_to_edge:
		case rsx::texture_wrap_mode::clamp:
			return MTL::SamplerAddressModeClampToEdge;
		case rsx::texture_wrap_mode::border:
			return MTL::SamplerAddressModeClampToBorderColor;
		case rsx::texture_wrap_mode::mirror_once_clamp_to_edge:
		case rsx::texture_wrap_mode::mirror_once_border:
		case rsx::texture_wrap_mode::mirror_once_clamp:
			// Metal has no mirror-once variant.  MirrorClampToEdge keeps the mirror
			// half and drops the border (RSX has no per-unit border fetch).
			return MTL::SamplerAddressModeMirrorClampToEdge;
		}

		return MTL::SamplerAddressModeClampToEdge;
	}

	MTL::SamplerMinMagFilter get_min_mag_filter(rsx::texture_minify_filter filter)
	{
		switch (filter)
		{
		case rsx::texture_minify_filter::nearest:
		case rsx::texture_minify_filter::nearest_nearest:
		case rsx::texture_minify_filter::nearest_linear:
			return MTL::SamplerMinMagFilterNearest;
		case rsx::texture_minify_filter::linear:
		case rsx::texture_minify_filter::linear_nearest:
		case rsx::texture_minify_filter::linear_linear:
		case rsx::texture_minify_filter::convolution_min:
			return MTL::SamplerMinMagFilterLinear;
		}

		return MTL::SamplerMinMagFilterNearest;
	}

	MTL::SamplerMinMagFilter get_min_mag_filter(rsx::texture_magnify_filter filter)
	{
		switch (filter)
		{
		case rsx::texture_magnify_filter::nearest:
			return MTL::SamplerMinMagFilterNearest;
		case rsx::texture_magnify_filter::linear:
		case rsx::texture_magnify_filter::convolution_mag:
			return MTL::SamplerMinMagFilterLinear;
		}

		return MTL::SamplerMinMagFilterNearest;
	}

	MTL::SamplerMipFilter get_mip_filter(rsx::texture_minify_filter filter)
	{
		switch (filter)
		{
		case rsx::texture_minify_filter::nearest:
		case rsx::texture_minify_filter::linear:
			// The minify filter names the mipmap base level (gcm_enums.h:1526-1527).
			return MTL::SamplerMipFilterNotMipmapped;
		case rsx::texture_minify_filter::nearest_nearest:
		case rsx::texture_minify_filter::linear_nearest:
			return MTL::SamplerMipFilterNearest;
		case rsx::texture_minify_filter::nearest_linear:
		case rsx::texture_minify_filter::linear_linear:
			return MTL::SamplerMipFilterLinear;
		case rsx::texture_minify_filter::convolution_min:
			// Vulkan keeps the linear min filter but sets sample_mipmaps = false
			// (VKFormats.cpp:44), so the chain is not sampled.
			return MTL::SamplerMipFilterNotMipmapped;
		}

		return MTL::SamplerMipFilterNotMipmapped;
	}

	u32 get_max_anisotropy(rsx::texture_max_anisotropy aniso)
	{
		u32 samples;

		switch (aniso)
		{
		case rsx::texture_max_anisotropy::x1: samples = 1; break;
		case rsx::texture_max_anisotropy::x2: samples = 2; break;
		case rsx::texture_max_anisotropy::x4: samples = 4; break;
		case rsx::texture_max_anisotropy::x6: samples = 6; break;
		case rsx::texture_max_anisotropy::x8: samples = 8; break;
		case rsx::texture_max_anisotropy::x10: samples = 10; break;
		case rsx::texture_max_anisotropy::x12: samples = 12; break;
		case rsx::texture_max_anisotropy::x16: samples = 16; break;
		default: samples = 1; break;
		}

		// Metal accepts only the powers of two 1, 2, 4, 8 and 16 (K1).  Round up,
		// because the guest asked for at least this many samples, and clamp to the
		// Metal ceiling.
		return std::min(rsx::next_pow2(samples), 16u);
	}

	f32 get_sampler_lod_bias(rsx::texture_minify_filter filter, f32 bias)
	{
		if (get_mip_filter(filter) == MTL::SamplerMipFilterNearest)
		{
			// Round to nearest 0.5 to match the Vulkan path (VKDraw.cpp:506-511).
			bias = std::floor(bias * 2.0f + 0.5f) * 0.5f;
		}

		return std::clamp(bias, -16.0f, 15.999f);
	}

	MTL::SamplerBorderColor get_closest_border_color(const color4f& color)
	{
		// Metal has three border colours (04 R18).  A bright colour becomes white, then
		// an opaque colour becomes black, then transparent black.
		if ((color.r + color.g + color.b) > 1.35f)
		{
			return MTL::SamplerBorderColorOpaqueWhite;
		}

		if (color.a > 0.5f)
		{
			return MTL::SamplerBorderColorOpaqueBlack;
		}

		return MTL::SamplerBorderColorTransparentBlack;
	}

	namespace
	{
		// TODO(excise): level 5; MTL_PROBE_VARIANT=lod0 pins every sampler to
		// level zero, with no bias and no filtering.  A one-texel replacement
		// texture removes UV and LOD together, so it cannot tell a wrong mip
		// level from a wrong coordinate.  This arm changes only sampler state:
		// the shader programs and the pipeline archive are untouched.
		bool diagnostic_force_lod0()
		{
			static const bool enabled = probe::variant("lod0");
			return enabled;
		}

		// The fields shared by the two texture classes.  The comparison sampler is
		// selected by the sampled format: the RSX compares a fetched depth against
		// the reference instead of filtering it (VKDraw.cpp:404-410).
		template <typename Texture>
		sampler_state capture_sampler(const Texture& texture)
		{
			sampler_state state;

			state.wrap_s = texture.wrap_s();
			state.wrap_t = texture.wrap_t();
			state.wrap_r = texture.wrap_r();
			state.min_filter = texture.min_filter();
			state.mag_filter = texture.mag_filter();

			// The LOD range is clamped to the resident mip chain, because the guest
			// value can exceed it (VKDraw.cpp:467-518).  The bias is only sampled
			// when the chain has mips, and is quantized for Metal in the helper.
			const u32 mipmaps = texture.get_exact_mipmap_count();
			if (get_mip_filter(state.min_filter) != MTL::SamplerMipFilterNotMipmapped && mipmaps > 1)
			{
				state.min_lod = std::min(texture.min_lod(), static_cast<f32>(mipmaps - 1));
				state.max_lod = std::min(texture.max_lod(), static_cast<f32>(mipmaps - 1));
				state.lod_bias = get_sampler_lod_bias(state.min_filter, texture.bias());
			}

			const u32 format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
			state.depth_compare = (format >= CELL_GCM_TEXTURE_DEPTH24_D8 && format <= CELL_GCM_TEXTURE_DEPTH16_FLOAT);

			// TODO(excise): level 5; pin the sample to level zero.  A splotch that
			// vanishes here was a mip/LOD/filter fault; one that survives is after
			// the sample.
			if (diagnostic_force_lod0())
			{
				state.min_lod = 0.0f;
				state.max_lod = 0.0f;
				state.lod_bias = 0.0f;
				state.force_nearest = true;
			}

			return state;
		}
	}

	sampler_state capture_fragment_sampler(const rsx::rsx_state& regs, u8 unit,
		const rsx::texture_format_ex* resolved_format_ex)
	{
		const auto& texture = regs.fragment_textures[unit];
		sampler_state state = capture_sampler(texture);

		// The SNORM expansion is part of the RSX border colour
		// (RSXTexture.cpp:376-378; VKDraw.cpp:412-413).
		const color4f border = texture.remapped_border_color(texture.argb_signed() != 0);
		state.border_color = get_closest_border_color(border);

		// Metal has three border colours; a guest colour that is not one of them
		// is returned by the shader instead (T11).  The sampler clamps to the
		// edge on the axes the shader tests, so the fetch itself is valid.
		if (rsx::is_border_clamped_texture(texture))
		{
			const bool preset =
				(border.r == 0.0f && border.g == 0.0f && border.b == 0.0f && (border.a == 0.0f || border.a == 1.0f)) ||
				(border.r == 1.0f && border.g == 1.0f && border.b == 1.0f && border.a == 1.0f);

			if (!preset)
			{
				state.border_value = border;

				// R3-33: a cube map is sampled with a direction vector, whose
				// components are outside [0, 1] for most faces.  The shader's
				// per-axis test would classify those faces as border, so the S/T
				// bits are only meaningful on a 1D/2D/3D texture.
				if (!texture.cubemap() && texture.wrap_s() == rsx::texture_wrap_mode::border)
				{
					state.border_axis_mask |= (1u << rsx::texture_control_bits::BORDER_S);
				}

				if (!texture.cubemap() && texture.dimension() != rsx::texture_dimension::dimension1d &&
					texture.wrap_t() == rsx::texture_wrap_mode::border)
				{
					state.border_axis_mask |= (1u << rsx::texture_control_bits::BORDER_T);
				}

				if (texture.dimension() == rsx::texture_dimension::dimension3d &&
					texture.wrap_r() == rsx::texture_wrap_mode::border)
				{
					state.border_axis_mask |= (1u << rsx::texture_control_bits::BORDER_R);
				}
			}
		}

		// The comparison reference is SET_TEXTURE_ADDRESS.zfunc.
		state.compare = texture.zfunc();
		state.max_aniso = get_max_anisotropy(texture.max_aniso());

		// The shader re-expands signed channels and applies gamma, and the depth
		// pack is decoded after the fetch.  Linear filtering runs before that
		// work, so it would filter the undecoded value (VKDraw.cpp:419-437).
		// A gamma texture whose host format has an sRGB view is the exception: the
		// hardware expands it, so it filters like any other colour texture (T8).
		//
		// The resolved word carries the view the cache chose: it has the gamma bits
		// cleared when an sRGB view is bound, so the sampler and the shader control
		// word make the same decision (L-1).
		const rsx::texture_format_ex format_ex =
			resolved_format_ex ? *resolved_format_ex : texture.format_ex();
		const u32 format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
		const bool gamma_in_shader = format_ex.hw_SRGB_possible() && !guest_format_has_srgb_host(format);
		// L-1: a comparison sampler is not forced to nearest.  The hardware
		// compares each tap and filters the comparison results, which is the
		// PCF the guest asks for with a linear filter; Vulkan leaves the guest
		// filter in place for the same reason.  Only a value the shader decodes
		// after the fetch must not be filtered first.
		state.force_nearest =
			(format_ex.texel_remap_control & rsx::texture_control_bits::SEXT_MASK) != 0 ||
			gamma_in_shader;

		// L-27: `force_nearest` also switches the mip filter to nearest, so the
		// bias must be quantised for that filter and not for the guest's, or a
		// gamma or signed-channel texture keeps a half-step offset it never asked
		// for.  The clamp inside the helper applies either way.
		if (state.force_nearest)
		{
			state.lod_bias = get_sampler_lod_bias(rsx::texture_minify_filter::nearest_nearest, texture.bias());
		}

		return state;
	}

	sampler_state capture_vertex_sampler(const rsx::rsx_state& regs, u8 unit)
	{
		// A vertex texture has no zfunc or signed-channel register, so it is never
		// a comparison sampler and its border colour carries no expansion.
		const auto& texture = regs.vertex_textures[unit];
		sampler_state state = capture_sampler(texture);

		// A vertex fetch has no derivatives, so Vulkan and OpenGL force nearest and
		// do not filter across the mip chain (VKDraw.cpp:606-619).  Vulkan still
		// selects a mip with MIPMAP_MODE_NEAREST, not "no mipmapping", so the Metal
		// minify mode must carry the nearest mip selection: a plain `nearest` maps
		// to SamplerMipFilterNotMipmapped, whose samples all come from level 0
		// (MTLSampler.h:32) and make the LOD range inert (T9).
		state.min_filter = rsx::texture_minify_filter::nearest_nearest;
		state.mag_filter = rsx::texture_magnify_filter::nearest;
		const f32 max_level = static_cast<f32>(std::max<u32>(texture.get_exact_mipmap_count(), 1) - 1);
		state.min_lod = std::min(texture.min_lod(), max_level);
		state.max_lod = std::min(texture.max_lod(), max_level);
		state.lod_bias = 0.0f;

		// CELL_GCM_TEXTURE_UN selects unnormalized coordinates.  Metal requires
		// clamp-to-edge on R and no mip filter for that mode (VKDraw.cpp:594,608,617;
		// KK kk_sampler.c:52-60, :108-110).  A vertex texture is 2D, so R is unused
		// otherwise; Vulkan binds repeat there.
		state.unnormalized_coords = (texture.format() & CELL_GCM_TEXTURE_UN) != 0;
		state.wrap_r = state.unnormalized_coords
			? rsx::texture_wrap_mode::clamp_to_edge
			: rsx::texture_wrap_mode::wrap;

		state.border_color = get_closest_border_color(texture.remapped_border_color());
		state.depth_compare = false;

		return state;
	}

	sampler_state stencil_mirror_sampler()
	{
		// Clamp-to-border with an opaque-black border, nearest, no mip
		// (VKDraw.cpp:707-717).
		sampler_state state;
		state.wrap_s = state.wrap_t = state.wrap_r = rsx::texture_wrap_mode::border;
		state.border_color = MTL::SamplerBorderColorOpaqueBlack;

		return state;
	}

	MTL::SamplerState* create_sampler_state(MTL::Device* device, const sampler_state& state)
	{
		MTL::SamplerDescriptor* descriptor = MTL::SamplerDescriptor::alloc()->init();

		// The draw path binds samplers by gpuResourceID inside an argument
		// buffer, so the descriptor has to allow it (C11).
		descriptor->setSupportArgumentBuffers(true);

		descriptor->setSAddressMode((state.border_axis_mask & (1u << rsx::texture_control_bits::BORDER_S)) ? MTL::SamplerAddressModeClampToEdge : get_address_mode(state.wrap_s));
		descriptor->setTAddressMode((state.border_axis_mask & (1u << rsx::texture_control_bits::BORDER_T)) ? MTL::SamplerAddressModeClampToEdge : get_address_mode(state.wrap_t));
		descriptor->setRAddressMode((state.border_axis_mask & (1u << rsx::texture_control_bits::BORDER_R)) ? MTL::SamplerAddressModeClampToEdge : get_address_mode(state.wrap_r));
		if (state.force_nearest)
		{
			// The filter must not run on the stored value; the shader decodes it.
			// The mip chain stays available, with nearest selection, as in Vulkan.
			descriptor->setMinFilter(MTL::SamplerMinMagFilterNearest);
			descriptor->setMagFilter(MTL::SamplerMinMagFilterNearest);
			descriptor->setMipFilter(MTL::SamplerMipFilterNearest);
		}
		else
		{
			descriptor->setMinFilter(get_min_mag_filter(state.min_filter));
			descriptor->setMagFilter(get_min_mag_filter(state.mag_filter));
			descriptor->setMipFilter(get_mip_filter(state.min_filter));
			descriptor->setMaxAnisotropy(state.max_aniso);
		}

		descriptor->setLodMinClamp(state.min_lod);
		descriptor->setLodMaxClamp(state.max_lod);
		descriptor->setLodBias(state.lod_bias);
		descriptor->setBorderColor(state.border_color);
		descriptor->setNormalizedCoordinates(!state.unnormalized_coords);

		if (state.unnormalized_coords)
		{
			// M-2: Apple requires a non-normalized sampler to use clamp address
			// modes, no mip filter, equal min and mag filters and anisotropy 1
			// (Metal Shading Language spec, sampler state).  Enforcing it here
			// covers vertex and fragment samplers; the guest's wrap modes apply to
			// the normalized case only, because an unnormalized fetch outside the
			// image is defined as the edge texel by Metal.
			descriptor->setSAddressMode(MTL::SamplerAddressModeClampToEdge);
			descriptor->setTAddressMode(MTL::SamplerAddressModeClampToEdge);
			descriptor->setRAddressMode(MTL::SamplerAddressModeClampToEdge);
			// Metal only requires min == mag here, so the guest magnify filter
			// applies to both: an unnormalized unit can still be bilinear.
			const MTL::SamplerMinMagFilter unnormalized_filter = get_min_mag_filter(state.mag_filter);
			descriptor->setMinFilter(unnormalized_filter);
			descriptor->setMagFilter(unnormalized_filter);
			descriptor->setMipFilter(MTL::SamplerMipFilterNotMipmapped);
			descriptor->setMaxAnisotropy(1);
			descriptor->setLodMinClamp(0.0f);
			descriptor->setLodMaxClamp(0.0f);
		}

		if (state.depth_compare)
		{
			// The sampler sees the reference first, the RSX compares the texel first,
			// so a directed function is swapped (VKDraw.cpp:32-45, REVIEW-FINDINGS.md A7).
			descriptor->setCompareFunction(get_compare_function(state.compare, true));
		}

		MTL::SamplerState* result = device->newSamplerState(descriptor);

		descriptor->release();
		return result;
	}

	bool operator==(const sampler_state& a, const sampler_state& b)
	{
		return a.wrap_s == b.wrap_s && a.wrap_t == b.wrap_t && a.wrap_r == b.wrap_r && a.min_filter == b.min_filter && a.mag_filter == b.mag_filter && sampler_key_lod(a.min_lod) == sampler_key_lod(b.min_lod) && sampler_key_lod(a.max_lod) == sampler_key_lod(b.max_lod) && sampler_key_lod(a.lod_bias) == sampler_key_lod(b.lod_bias) && a.max_aniso == b.max_aniso && a.unnormalized_coords == b.unnormalized_coords && a.border_color == b.border_color && a.border_axis_mask == b.border_axis_mask && a.depth_compare == b.depth_compare && a.compare == b.compare && a.force_nearest == b.force_nearest;
	}

	u64 hash_sampler_state(const sampler_state& state)
	{
		// The comparison function is a 16-bit GL constant, so the fields are hashed
		// at their own widths.  A packed word cannot hold them: a four-bit slot for
		// `compare` overlapped `depth_compare` and survived only because the current
		// comparison values happen to be small.
		usz hash = rpcs3::hash64(rpcs3::fnv_seed, static_cast<u16>(state.wrap_s));
		hash = rpcs3::hash64(hash, static_cast<u16>(state.wrap_t));
		hash = rpcs3::hash64(hash, static_cast<u16>(state.wrap_r));
		hash = rpcs3::hash64(hash, static_cast<u16>(state.min_filter));
		hash = rpcs3::hash64(hash, static_cast<u16>(state.mag_filter));
		hash = rpcs3::hash64(hash, static_cast<u32>(state.border_color));
		hash = rpcs3::hash64(hash, state.border_axis_mask);
		hash = rpcs3::hash64(hash, static_cast<u16>(state.compare));
		hash = rpcs3::hash64(hash, static_cast<u8>(state.depth_compare));
		hash = rpcs3::hash64(hash, static_cast<u8>(state.force_nearest));
		hash = rpcs3::hash64(hash, static_cast<u8>(state.unnormalized_coords));
		hash = rpcs3::hash64(hash, state.max_aniso);
		hash = rpcs3::hash64(hash, std::bit_cast<u32>(sampler_key_lod(state.min_lod)));
		hash = rpcs3::hash64(hash, std::bit_cast<u32>(sampler_key_lod(state.max_lod)));
		return rpcs3::hash64(hash, std::bit_cast<u32>(sampler_key_lod(state.lod_bias)));
	}

	void sampler_cache::shutdown()
	{
		for (const auto& [key, value] : m_cache)
		{
			value.object->release();
		}

		m_cache.clear();
		m_order.clear();

		// At shutdown the device has idled, so retired samplers can go too.
		m_retired.release_all([](MTL::SamplerState* object) { object->release(); });

		if (m_fallback)
		{
			m_fallback->release();
			m_fallback = nullptr;
		}

		m_device = nullptr;
		m_resources = nullptr;
	}

	void sampler_cache::collect()
	{
		if (!m_resources)
		{
			return;
		}

		m_retired.collect(
			[this](u64 value) { return m_resources->rsx_complete(value); },
			[](MTL::SamplerState* object) { object->release(); });
	}

	MTL::SamplerState* sampler_cache::get(const sampler_state& state)
	{
		const auto found = m_cache.find(state);
		if (found != m_cache.end())
		{
			// C-29: promote to most-recently-used.
			m_order.splice(m_order.begin(), m_order, found->second.position);
			return found->second.object;
		}

		MTL::SamplerState* object = nullptr;

		if (m_cache.size() >= max_samplers)
		{
			// C-29: evict the least-recently-used object.  The cache is capped below
			// the device's sampler limit, so a nil build below only happens for a
			// genuinely impossible state.
			const sampler_state& victim = m_order.back();
			const auto victim_it = m_cache.find(victim);

			if (victim_it != m_cache.end())
			{
				// A command buffer holds no strong reference to a sampler it
				// binds, so the object must survive until every commit that can
				// name it has signalled.  Retire it on the completion timeline
				// instead of releasing it under a possibly in-flight command.
				const u64 value = m_resources ? m_resources->open_commit_value() : 0;

				if (value == 0)
				{
					// No commit is open, so nothing recorded can name this sampler.
					victim_it->second.object->release();
				}
				else
				{
					m_retired.push(victim_it->second.object, value);
				}

				m_cache.erase(victim_it);
			}

			m_order.pop_back();
		}

		object = create_sampler_state(m_device, state);

		if (!object)
		{
			// C-29: a nil sampler binds an empty unit.  Build one default sampler and
			// keep serving it, so the unit reads as clamp-to-edge nearest instead of
			// reading nothing.
			if (!m_failure_logged)
			{
				rsx_log.error("Metal 4: a sampler could not be created; using the fallback sampler");
				m_failure_logged = true;
			}

			if (!m_fallback)
			{
				sampler_state fallback;
				m_fallback = create_sampler_state(m_device, fallback);
			}

			return m_fallback;
		}

		m_order.push_front(state);
		m_cache.emplace(state, entry{ object, m_order.begin() });
		return object;
	}
}

#endif // RSX_ENABLE_METAL4
