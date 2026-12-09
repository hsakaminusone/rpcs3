#include "MTLHandles.h"
#include "util/logs.hpp"

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	std::array<MTL::TextureSwizzle, 4> apply_swizzle_remap(const std::array<MTL::TextureSwizzle, 4>& layout, const rsx::texture_channel_remap_t& decoded_remap)
	{
		return decoded_remap.remap<MTL::TextureSwizzle>(layout, MTL::TextureSwizzleZero, MTL::TextureSwizzleOne);
	}

	void swap_guest_words(void* data, u64 size, u32 element_size)
	{
		u8* const bytes = static_cast<u8*>(data);

		if (!bytes)
		{
			return;
		}

		if (element_size == 2)
		{
			for (u64 offset = 0; offset + 2 <= size; offset += 2)
			{
				const u8 first = bytes[offset];
				bytes[offset] = bytes[offset + 1];
				bytes[offset + 1] = first;
			}
		}
		else if (element_size == 4)
		{
			for (u64 offset = 0; offset + 4 <= size; offset += 4)
			{
				const u8 first = bytes[offset];
				const u8 second = bytes[offset + 1];
				bytes[offset] = bytes[offset + 3];
				bytes[offset + 1] = bytes[offset + 2];
				bytes[offset + 2] = second;
				bytes[offset + 3] = first;
			}
		}
	}

	texture* texture::get_view(const rsx::texture_channel_remap_t& remap)
	{
		if (m_image != this)
		{
			return m_image->get_view(remap);
		}

		const MTL::TextureType source_type = value()->textureType();

		if (source_type != MTL::TextureType2D && source_type != MTL::TextureTypeCube &&
			source_type != MTL::TextureType2DArray && source_type != MTL::TextureType3D)
		{
			return this;
		}

		constexpr std::array<MTL::TextureSwizzle, 4> identity_layout = {
			MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };

		const auto layout = apply_swizzle_remap(m_native_layout, remap);

		// Metal keeps no swizzle on the base texture, so a view is wanted whenever the
		// composed map is not the identity.  An identity remap alone does not settle it:
		// a format whose host channel order differs from the guest's still needs the view
		// (glutils/image.cpp:481-490 applies the same map to the GL texture itself).
		if (layout == identity_layout)
		{
			return this;
		}

		if (const auto found = m_views.find(remap.encoded); found != m_views.end())
		{
			return found->second.get();
		}

		const MTL::TextureSwizzleChannels channels = MTL::TextureSwizzleChannels::Make(layout[1], layout[2], layout[3], layout[0]);

		// A multisampled source keeps its type.  A cube view stays a cube: the
		// six faces are its slice range, not six 2D array elements.  A 3D view
		// uses depth for the slice range; a 2D array uses its array length.
		// Forcing a cube to 2D makes a texturecube sampling declaration read only
		// one face (B6, REVIEW-FINDINGS.md B14/TX7).
		MTL::TextureType type = source_type;
		if (sample_count() > 1)
		{
			type = MTL::TextureType2DMultisample;
		}

		const NS::UInteger slices =
			source_type == MTL::TextureTypeCube ? 6u :
			source_type == MTL::TextureType3D ? value()->depth() :
			value()->arrayLength();

		auto view = std::make_unique<texture>(m_resources);
		view->m_image = this;
		view->m_view_channels = channels;
		view->m_view_channels_set = true;
		view->assign(value()->newTextureView(pixel_format(), type,
			NS::Range::Make(0, value()->mipmapLevelCount()),
			NS::Range::Make(0, slices),
			channels));

		if (!view->value())
		{
			// G-2: a failed view allocation must not become a nil image the shader
			// reads.  Fall back to the unswizzled base image, which is valid.
			rsx_log.error("Metal 4: a texture view could not be created; using the base image");
			return this;
		}

		texture* result = view.get();
		m_views.emplace(remap.encoded, std::move(view));
		return result;
	}

	texture* texture::get_format_view(MTL::PixelFormat format)
	{
		if (format == MTL::PixelFormat::PixelFormatInvalid || format == pixel_format())
		{
			return this;
		}

		// C-33: the view is built from the root image, never from a swizzled
		// view.  A view of a view asks Metal to compose two channel maps, which it
		// may do, so an sRGB view of a remapped section could sample permuted
		// channels (P2 T8 caveat).  The channel map the unit asked for is already
		// composed on this object, so the root can carry it directly.
		texture* root = (m_image != this) ? m_image : this;

		const MTL::TextureSwizzleChannels channels = m_view_channels_set ? m_view_channels : MTL::TextureSwizzleChannels::Make(MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue, MTL::TextureSwizzleAlpha);

		// The cache is keyed by the pair, so a unit that samples the same section
		// through two channel maps keeps both views, and a plain sRGB request no
		// longer throws away the remapped one.
		const u64 key = (static_cast<u64>(format) << 40) |
			(static_cast<u64>(channels.red) << 24) | (static_cast<u64>(channels.green) << 16) |
			(static_cast<u64>(channels.blue) << 8) | static_cast<u64>(channels.alpha);

		if (const auto found = root->m_format_views.find(key); found != root->m_format_views.end())
		{
			return found->second.get();
		}

		MTL::TextureType type = root->value()->textureType();
		if (root->sample_count() > 1)
		{
			type = MTL::TextureType2DMultisample;
		}

		const NS::UInteger slices =
			type == MTL::TextureTypeCube ? 6u :
			type == MTL::TextureType3D   ? root->value()->depth() :
										   root->value()->arrayLength();

		MTL::Texture* image = root->value()->newTextureView(format, type,
			NS::Range::Make(0, root->value()->mipmapLevelCount()),
			NS::Range::Make(0, slices),
			channels);

		// A view the device refused is not a usable image; the caller keeps the
		// root rather than binding a null view (F-2).
		if (!image)
		{
			return this;
		}

		auto view = std::make_unique<texture>(m_resources);
		view->m_image = root;
		view->m_view_channels = channels;
		view->m_view_channels_set = true;
		view->assign(image);

		texture* result = view.get();
		root->m_format_views.emplace(key, std::move(view));
		return result;
	}

	void texture::retire_view(std::unique_ptr<texture>& view)
	{
		if (!view)
		{
			return;
		}

		if (MTL::Texture* image = view->value(); image && m_resources)
		{
			view->disown();
			m_resources->defer_release(image);

			const u32 slot = m_resources->retired_view_count.fetch_add(1, std::memory_order_acq_rel);

			if (slot < resource_manager::retired_view_capacity)
			{
				m_resources->retired_view_ids[slot].store(view->view_id(), std::memory_order_release);
			}
			else
			{
				// More views retired between two draws than the ring holds.  The
				// renderer falls back to dirtying every unit for that draw.
				m_resources->retired_view_overflow.store(true, std::memory_order_release);
			}
		}

		view.reset();
	}

	texture* texture::stencil_view()
	{
		return (m_image != this) ? m_image->stencil_view() : nullptr;
	}
}

#endif // RSX_ENABLE_METAL4
