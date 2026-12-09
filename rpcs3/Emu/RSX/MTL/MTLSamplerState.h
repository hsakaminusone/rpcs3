#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLDepthStencil.h"

#include "Emu/RSX/gcm_enums.h"
#include "Emu/RSX/Utils/color_utils.hpp"

#include <cmath>
#include <deque>
#include <functional>
#include <list>
#include <unordered_map>

namespace rsx
{
	struct rsx_state;
	struct texture_format_ex;
}

namespace mtl
{
	// The latched sampler state (LLD-texture §3.2).  This is the key of the
	// MTL::SamplerState, so it holds only the fields that build the object.  The
	// remaining bits of the address word (unsigned_remap, gamma, signed_remap) are
	// format-decode state, not sampler state (RSXTexture.cpp:68-126).
	struct sampler_state
	{
		rsx::texture_wrap_mode wrap_s = rsx::texture_wrap_mode::wrap;
		rsx::texture_wrap_mode wrap_t = rsx::texture_wrap_mode::wrap;
		rsx::texture_wrap_mode wrap_r = rsx::texture_wrap_mode::wrap;

		rsx::texture_minify_filter min_filter = rsx::texture_minify_filter::nearest;
		rsx::texture_magnify_filter mag_filter = rsx::texture_magnify_filter::nearest;

		// CELL_GCM_TEXTURE_UN on a vertex unit.  Metal samples unnormalized
		// coordinates only with clamp-to-edge on R and no mip filter (TX2).
		bool unnormalized_coords = false;

		f32 min_lod = 0.0f;
		f32 max_lod = 0.0f;
		f32 lod_bias = 0.0f;
		u32 max_aniso = 1;

		MTL::SamplerBorderColor border_color = MTL::SamplerBorderColorTransparentBlack;

		// Metal has three border colours.  A guest colour that is not one of them
		// is returned by the shader, which reads it from the texture parameters,
		// and the sampler clamps to the edge on the axes named here by
		// rsx::texture_control_bits BORDER_S/T/R (T11).
		u32 border_axis_mask = 0;
		color4f border_value{};

		// A shadow sampler compares instead of filtering.  The caller sets the flag
		// from current_fp_texture_state.shadow_textures (RSXThread.cpp:2599-2605); the
		// compare value is SET_TEXTURE_ADDRESS.zfunc (LLD-texture §3.2).
		bool depth_compare = false;
		rsx::comparison_function compare = rsx::comparison_function::always;

		// The guest format needs a decode after the fetch: signed expansion, gamma
		// or a depth-pack decode.  Filtering the stored value before that decode is
		// not the same operation, so such a sampler is nearest (VKDraw.cpp:419-437).
		bool force_nearest = false;
	};

	// Read one fragment texture unit.  The texture descriptors are undecoded inputs,
	// so the caller passes the context's register state explicitly.
	//
	// `resolved_format_ex` is the format of the view the cache actually bound, when
	// it differs from the guest register state.  The cache clears the gamma bits
	// when it samples a gamma texture through an sRGB view, so the sampler has to
	// make the same decision on the same word; otherwise it keeps forcing nearest
	// on a texture the hardware is already expanding (L-1).  Null means the guest
	// format, which is the right answer when no view was substituted.
	sampler_state capture_fragment_sampler(const rsx::rsx_state& regs, u8 unit,
		const rsx::texture_format_ex* resolved_format_ex = nullptr);

	// Read one vertex texture unit.  A vertex texture has no anisotropy and no
	// comparison.
	sampler_state capture_vertex_sampler(const rsx::rsx_state& regs, u8 unit);

	// The sampler of a redirected depth unit's stencil half.  It is separate from
	// the unit's sampler because that sampler may be a comparison sampler, which
	// cannot read the stencil (VKDraw.cpp:707-717).
	sampler_state stencil_mirror_sampler();

	MTL::SamplerAddressMode get_address_mode(rsx::texture_wrap_mode mode);
	MTL::SamplerMinMagFilter get_min_mag_filter(rsx::texture_minify_filter filter);
	MTL::SamplerMinMagFilter get_min_mag_filter(rsx::texture_magnify_filter filter);

	// The minify filter carries the mip mode as well as the min filter
	// (gcm_enums.h:1524-1533; CONFLICTS.md C4).
	MTL::SamplerMipFilter get_mip_filter(rsx::texture_minify_filter filter);

	// Metal's maxAnisotropy is 1..16 (04 §2.1 #15).
	u32 get_max_anisotropy(rsx::texture_max_anisotropy aniso);

	// Quantize the guest LOD bias for the sampler.  A nearest mip filter is
	// rounded to the nearest 0.5 like Vulkan, and the result is clamped to the
	// Metal range [-16, 15.999] (VKDraw.cpp:506-511; MTLSamplerDescriptor).
	f32 get_sampler_lod_bias(rsx::texture_minify_filter filter, f32 bias);

	// The custom border colour falls back to the closest of the three Metal values
	// (04 R18).  The SNORM re-expansion runs first (RSXTexture.cpp:368-436).
	MTL::SamplerBorderColor get_closest_border_color(const color4f& color);

	// Build the immutable object.  The caller owns the result.
	MTL::SamplerState* create_sampler_state(MTL::Device* device, const sampler_state& state);

	// C-29: the guest LOD values are floats but the sampler only distinguishes
	// them at 1/256, so the key is quantised there rather than on every distinct
	// float.  A NaN is folded to zero so it can never poison a hash.
	inline f32 sampler_key_lod(f32 value)
	{
		if (!std::isfinite(value))
		{
			return 0.0f;
		}

		return std::round(value * 256.0f) / 256.0f;
	}

	// The value semantics of the latch, so it can key the cache.  A memcmp would
	// read the padding the members leave behind.
	bool operator==(const sampler_state& a, const sampler_state& b);
	u64 hash_sampler_state(const sampler_state& state);

	// The sampler object cache (LLD-texture §3.2).  The latch has few bits and the
	// RSX cycles through a handful of sampler configurations, so an object is built
	// once and reused.  The object is never released while the cache lives, because
	// a Metal 4 command buffer holds no strong reference to what it binds
	// (HLD-02 I7).
	//
	// C-29: the key is the full float LOD/bias and the table had no bound.  The
	// device's sampler count is finite (~2048), past which newSamplerState returns
	// nil and the unit silently reads nothing.  The cache is now an LRU capped well
	// below that, and a nil build falls back to a default sampler.
	class resource_manager;

	// Objects evicted from a cache whose users are GPU commands already
	// recorded.  Commit values are monotone, so only the front needs checking:
	// once it has completed, everything behind it has too.  Templated on the
	// object type so the retire logic is testable without a Metal device.
	template <typename Object>
	class retire_queue
	{
	public:
		void push(Object* object, u64 commit_value)
		{
			m_queue.push_back({ object, commit_value });
		}

		bool empty() const { return m_queue.empty(); }
		usz size() const { return m_queue.size(); }

		// Release every entry whose commit has completed.
		void collect(const std::function<bool(u64)>& complete, const std::function<void(Object*)>& release)
		{
			while (!m_queue.empty() && complete(m_queue.front().commit_value))
			{
				release(m_queue.front().object);
				m_queue.pop_front();
			}
		}

		void release_all(const std::function<void(Object*)>& release)
		{
			for (const auto& entry : m_queue)
			{
				release(entry.object);
			}

			m_queue.clear();
		}

	private:
		struct entry
		{
			Object* object = nullptr;
			u64 commit_value = 0; // the RSX commit that was recording when it was evicted
		};

		std::deque<entry> m_queue;
	};

	class sampler_cache
	{
	public:
		void init(MTL::Device* device, resource_manager* resources) { m_device = device; m_resources = resources; }
		void shutdown();

		MTL::SamplerState* get(const sampler_state& state);

		// Free evicted samplers whose last possible use has completed on the GPU.
		void collect();

	private:
		static constexpr usz max_samplers = 1024;

		struct hasher
		{
			usz operator()(const sampler_state& state) const { return hash_sampler_state(state); }
		};

		struct entry
		{
			MTL::SamplerState* object = nullptr;
			std::list<sampler_state>::iterator position;
		};

		MTL::Device* m_device = nullptr;
		resource_manager* m_resources = nullptr;
		retire_queue<MTL::SamplerState> m_retired;
		MTL::SamplerState* m_fallback = nullptr;
		bool m_failure_logged = false;
		std::list<sampler_state> m_order;
		std::unordered_map<sampler_state, entry, hasher> m_cache;
	};
}

#endif // RSX_ENABLE_METAL4
