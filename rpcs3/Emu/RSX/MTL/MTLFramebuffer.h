#pragma once

#include "MTLSurfaceCache.h"
#include "MTLSurfaceState.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Core/RSXFrameBuffer.h"

#include <array>

namespace mtl
{
	// The single format of the transient colour target a depth-only pass
	// carries so the fragment stage's sample-mask write takes effect.  A
	// depth-only pipeline declares this same format for its one attachment
	// with no writes and no blending, so the pass and the pipeline always
	// agree on attachment zero; the guest surface format the draw captured
	// is not consulted for this attachment.
	constexpr MTL::PixelFormat k_dummy_color_format = MTL::PixelFormatR8Unorm;

	// The attachment set of the current RSX framebuffer.  The store owns the
	// surfaces; this unit owns the pass that draws into them.  Metal has no
	// framebuffer object, so the set *is* the pass descriptor, rebuilt for each pass
	//
	class framebuffer
	{
	public:
		// Bind the surfaces the layout names and make them ready for drawing.  The
		// store decides reuse, aliasing and allocation.  An unchanged
		// layout keeps the current set, so the walk runs once per framebuffer change
		// and not once per draw.
		void bind(command_recorder& cmd, surface_cache& cache, const rsx::framebuffer_layout& layout, const rsx::surface_scaling_config_t& scaling);

		// Open a pass over the bound attachments.  `clear_mask` is the RSX clear
		// mask, or 0 for a load-only pass.  A set bit becomes a clear load action,
		// which clears the whole attachment, so the caller asks
		// surface_state::clear_covers_attachment() first and uses fill_pass when it
		// does not.
		MTL4::RenderCommandEncoder* open_pass(command_recorder& cmd, u32 clear_mask, const surface_state& state);

		// True when the bound set is byte-for-byte the one the open pass was built
		// from, so the next draw can be encoded into the same pass.  The pass key is
		// the descriptor's inputs, not the framebuffer layout alone: a surface swap,
		// a resolve-target change, a sample-count change or a zcull buffer change
		// all require a new descriptor.
		bool can_absorb() const;

		// Forget the open pass.  Called whenever the bound set is rebuilt.
		void reset();

		void reset_pass_key() { m_has_pass_key = false; }

		// The occlusion-query counter buffer.  Every pass carries it, because a
		// counter must keep its value across the passes of one query
		//.  The zcull backend owns the buffer and sets it once.
		void set_visibility_buffer(MTL::Buffer* buffer) { m_visibility = buffer; }

		// A guest framebuffer with no attachments still rasterises, so it needs a
		// pass: Metal refuses one without an attachment and counts no fragments in
		// it, while a depth-only pass builds and counts normally (probe cases A and
		// C).  The scratch image below is that attachment; it holds no guest data.
		// The scratch depth image is only an attachment when the bound set really
		// has no guest attachment.  The image outlives a reset so it can be
		// reused, but the flag is what says the current set asked for it.
		bool valid() const { return m_color_count != 0 || m_depth != nullptr || (m_use_scratch && m_scratch_depth != nullptr); }
		bool empty_pass() const { return m_color_count == 0 && m_depth == nullptr && m_use_scratch && m_scratch_depth != nullptr; }
		u8 color_count() const { return m_color_count; }
		u8 sample_count() const { return m_sample_count; }
		bool has_depth() const { return m_depth != nullptr; }
		surface* color(u32 index) const { return index < 4 ? m_color[index] : nullptr; }
		surface* depth() const { return m_depth; }
		u16 width() const { return m_width; }
		u16 height() const { return m_height; }
		MTL::LoadAction depth_load_action() const { return m_depth_load_action; }

	private:
		// The exact inputs of the open pass descriptor.  A draw that would rebuild
		// the same descriptor can share the encoder; anything else opens a new pass.
		struct pass_key
		{
			rsx::framebuffer_layout layout{};
			std::array<MTL::Texture*, 4> color{};
			MTL::Texture* depth = nullptr;
			// The no-attachment pass has no surface depth image, so its pass identity
			// carries the scratch one instead.
			MTL::Texture* scratch_depth = nullptr;
			// A depth/stencil-only pass carries a DontCare dummy colour
			// target, which is what makes Metal apply the shader's sample mask.
			MTL::Texture* dummy_color = nullptr;
			MTL::Buffer* visibility = nullptr;
			u8 color_count = 0;
			u8 sample_count = 1;
			u16 width = 0;
			u16 height = 0;

			bool matches(const pass_key& other) const;
		};

		pass_key current_key() const;

		// Allocate or resize the depth-only attachment of a pass with no guest
		// attachment.  The image holds no data (both actions are DontCare), so only
		// its extent and sample count matter.
		void ensure_scratch_depth(command_recorder& cmd, u8 samples);

		// Metal drops a fragment shader's [[sample_mask]]
		// write when the pass has no colour attachment, so a depth/stencil-only
		// pass that relies on the guest sample mask silently loses its coverage.
		// A memoryless colour target with DontCare load and store costs no memory
		// and makes the write take effect.  The image is not a guest surface and
		// never enters the logical colour count; a depth-only pipeline declares
		// the same format for a write-nothing attachment instead (see the
		// constant above), which is what keeps the two in agreement.
		void ensure_dummy_color(command_recorder& cmd, u8 samples);

		std::array<surface*, 4> m_color{};
		surface* m_depth = nullptr;
		MTL::Texture* m_scratch_depth = nullptr;
		u16 m_scratch_width = 0;
		u16 m_scratch_height = 0;
		u8 m_scratch_samples = 0;
		MTL::Texture* m_dummy_color = nullptr;
		u16 m_dummy_width = 0;
		u16 m_dummy_height = 0;
		u8 m_dummy_samples = 0;
		bool m_use_scratch = false;
		MTL::Buffer* m_visibility = nullptr;
		rsx::framebuffer_layout m_layout{};
		pass_key m_pass_key{};
		u8 m_color_count = 0;
		u8 m_sample_count = 1;
		// The load action the last opened pass used for its depth attachment.
		// The direct depth read is only sound under Load (see the draw path).
		MTL::LoadAction m_depth_load_action = MTL::LoadAction::LoadActionLoad;
		u16 m_width = 0;
		u16 m_height = 0;
		bool m_has_layout = false;
		bool m_has_pass_key = false;
	};

	// True when two layouts name the same attachment set, so the bound set is still
	// current.  The serialization tag and the write-enable flags are not part of it:
	// the first changes with every store tag and the second is a property of the
	// surfaces, not of the pass.
	bool same_framebuffer(const rsx::framebuffer_layout& a, const rsx::framebuffer_layout& b);
}

#endif // RSX_ENABLE_METAL4
