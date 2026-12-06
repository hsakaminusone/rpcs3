#include "MTLPassGraph.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLDevice.h"

namespace mtl
{
	void pass_graph::begin_segment()
	{
		m_open = {};
		m_open_valid = false;
		m_passes = 0;
		m_copies = 0;
		m_load_bytes = 0;
		m_store_bytes = 0;
		m_elided_bytes = 0;
		m_elisions = 0;
		m_copy_bytes = 0;
	}

	bool pass_graph::attach_overwritten(const pass_use& next, const attachment_key& key) const
	{
		bool overwritten = false;

		for (u32 index = 0; index < next.color_count; ++index)
		{
			const attachment_use& use = next.color[index];

			if (!(use.key == key))
			{
				continue;
			}

			// A resolve still has to write its target, so the attachment's own
			// store is never elided.  A pass that does not store leaves memory
			// untouched, so eliding the previous store would drop content a later
			// reader needs; only a pass that writes memory can replace it.  If any
			// attachment of this subresource loads, the old content is needed and
			// the store must happen.  A transient attachment has no memory to
			// replace, so it can never prove an overwrite either.
			if (use.transient || !use.stores || use.loads || use.resolves)
			{
				return false;
			}

			overwritten = true;
		}

		return overwritten;
	}

	void pass_graph::account_pass(const pass_use& pass)
	{
		++m_passes;

		for (u32 index = 0; index < pass.color_count; ++index)
		{
			const attachment_use& use = pass.color[index];

			if (use.loads && !use.transient)
			{
				m_load_bytes += use.bytes;
			}
		}

		if (pass.has_depth && pass.depth.loads && !pass.depth.transient)
		{
			m_load_bytes += pass.depth.bytes;
		}

		if (pass.has_stencil && pass.stencil.loads && !pass.stencil.transient)
		{
			m_load_bytes += pass.stencil.bytes;
		}
	}

	void pass_graph::begin_pass(const pass_use& pass)
	{
		account_pass(pass);
		m_open = pass;
		m_open_valid = true;
	}

	void pass_graph::note_copy(u64 bytes)
	{
		++m_copies;
		m_copy_bytes += bytes;
	}

	pass_graph::store_plan pass_graph::plan_boundary(const pass_use* next)
	{
		store_plan plan;

		if (!m_open_valid)
		{
			return plan;
		}

		for (u32 index = 0; index < m_open.color_count; ++index)
		{
			const attachment_use& use = m_open.color[index];

			// REVIEW VI §7.5: a transient attachment has nothing to store.  The
			// compiled action is DontCare whether the descriptor said Unknown or
			// DontCare, and there is no traffic to count.
			if (use.transient)
			{
				plan.color_store[index] = false;
				continue;
			}

			// A descriptor that already asks for DontCare stores nothing, so there
			// is no traffic to account and no store to elide.
			if (!use.stores)
			{
				continue;
			}

			const bool overwritten = next && !use.resolves && attach_overwritten(*next, use.key);

			plan.color_store[index] = !overwritten;

			if (overwritten)
			{
				plan.elided_bytes += use.bytes;
			}
			else
			{
				m_store_bytes += use.bytes;
			}
		}

		if (m_open.has_depth)
		{
			if (m_open.depth.transient)
			{
				plan.depth_store = false;
			}
			else if (m_open.depth.stores)
			{
				const attachment_use& use = m_open.depth;
				const bool overwritten = next && !use.resolves && next->has_depth && next->depth.stores &&
					!next->depth.loads && !next->depth.resolves && !next->depth.transient && next->depth.key == use.key;

				plan.depth_store = !overwritten;

				if (overwritten)
				{
					plan.elided_bytes += use.bytes;
				}
				else
				{
					m_store_bytes += use.bytes;
				}
			}
		}

		if (m_open.has_stencil)
		{
			if (m_open.stencil.transient)
			{
				plan.stencil_store = false;
			}
			else if (m_open.stencil.stores)
			{
				const attachment_use& use = m_open.stencil;
				const bool overwritten = next && !use.resolves && next->has_stencil && next->stencil.stores &&
					!next->stencil.loads && !next->stencil.resolves && !next->stencil.transient && next->stencil.key == use.key;

				plan.stencil_store = !overwritten;

				if (overwritten)
				{
					plan.elided_bytes += use.bytes;
				}
				else
				{
					m_store_bytes += use.bytes;
				}
			}
		}

		if (plan.elided_bytes)
		{
			++m_elisions;
			m_elided_bytes += plan.elided_bytes;
		}

		return plan;
	}

	bool pass_graph::attached(const attachment_key& key) const
	{
		if (!m_open_valid)
		{
			return false;
		}

		for (u32 index = 0; index < m_open.color_count; ++index)
		{
			if (m_open.color[index].key == key)
			{
				return true;
			}
		}

		return (m_open.has_depth && m_open.depth.key == key) ||
			(m_open.has_stencil && m_open.stencil.key == key);
	}

	u32 pass_graph::texel_size(u64 pixel_format)
	{
		switch (static_cast<MTL::PixelFormat>(pixel_format))
		{
		case MTL::PixelFormat::PixelFormatR8Unorm:
		case MTL::PixelFormat::PixelFormatR8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatR8Snorm:
		case MTL::PixelFormat::PixelFormatR8Uint:
		case MTL::PixelFormat::PixelFormatR8Sint:
			return 1;
		case MTL::PixelFormat::PixelFormatRG8Unorm:
		case MTL::PixelFormat::PixelFormatRG8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatRG8Snorm:
		case MTL::PixelFormat::PixelFormatRG8Uint:
		case MTL::PixelFormat::PixelFormatRG8Sint:
		case MTL::PixelFormat::PixelFormatR16Unorm:
		case MTL::PixelFormat::PixelFormatR16Snorm:
		case MTL::PixelFormat::PixelFormatR16Uint:
		case MTL::PixelFormat::PixelFormatR16Sint:
		case MTL::PixelFormat::PixelFormatR16Float:
		case MTL::PixelFormat::PixelFormatB5G6R5Unorm:
		case MTL::PixelFormat::PixelFormatBGR5A1Unorm:
		case MTL::PixelFormat::PixelFormatDepth16Unorm:
			return 2;
		case MTL::PixelFormat::PixelFormatBGRA8Unorm:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatRGBA8Snorm:
		case MTL::PixelFormat::PixelFormatRGBA8Uint:
		case MTL::PixelFormat::PixelFormatRGBA8Sint:
		case MTL::PixelFormat::PixelFormatRGB10A2Unorm:
		case MTL::PixelFormat::PixelFormatBGR10A2Unorm:
		case MTL::PixelFormat::PixelFormatRGB9E5Float:
		case MTL::PixelFormat::PixelFormatRG11B10Float:
		case MTL::PixelFormat::PixelFormatRG16Unorm:
		case MTL::PixelFormat::PixelFormatRG16Snorm:
		case MTL::PixelFormat::PixelFormatRG16Uint:
		case MTL::PixelFormat::PixelFormatRG16Sint:
		case MTL::PixelFormat::PixelFormatRG16Float:
		case MTL::PixelFormat::PixelFormatR32Float:
		case MTL::PixelFormat::PixelFormatR32Uint:
		case MTL::PixelFormat::PixelFormatR32Sint:
		case MTL::PixelFormat::PixelFormatDepth32Float:
		case MTL::PixelFormat::PixelFormatDepth32Float_Stencil8:
		case MTL::PixelFormat::PixelFormatX32_Stencil8:
		case MTL::PixelFormat::PixelFormatDepth24Unorm_Stencil8:
			return 4;
		case MTL::PixelFormat::PixelFormatStencil8:
			return 1;
		case MTL::PixelFormat::PixelFormatRGBA16Float:
		case MTL::PixelFormat::PixelFormatRGBA16Unorm:
		case MTL::PixelFormat::PixelFormatRGBA16Snorm:
		case MTL::PixelFormat::PixelFormatRGBA16Uint:
		case MTL::PixelFormat::PixelFormatRGBA16Sint:
		case MTL::PixelFormat::PixelFormatRG32Float:
		case MTL::PixelFormat::PixelFormatRG32Uint:
		case MTL::PixelFormat::PixelFormatRG32Sint:
			return 8;
		case MTL::PixelFormat::PixelFormatRGBA32Float:
		case MTL::PixelFormat::PixelFormatRGBA32Uint:
		case MTL::PixelFormat::PixelFormatRGBA32Sint:
			return 16;
		default:
			return 0;
		}
	}
}

#endif // RSX_ENABLE_METAL4
