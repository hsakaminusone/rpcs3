#pragma once

#include "MTLResourceManager.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Utils/color_utils.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <unordered_map>

namespace mtl
{
	// A Metal allocation held by the application.  A Metal 4 command buffer holds no
	// strong reference to the resources it uses, so an object must survive until the
	// frame that used it completes.  The handle therefore returns the allocation to
	// the resource manager, which releases it after the frame ring is idle
	// (HLD-02 I7).  A handle is never copied, because it owns the allocation.
	class handle
	{
	public:
		handle(const handle&) = delete;
		handle& operator=(const handle&) = delete;

		// Ownership has been handed to a timeline; the destructor must not release
		// the allocation a second time.  A cache that outlives one use queues the
		// release and then calls this, so eviction does not release twice.
		void disown()
		{
			m_allocation = nullptr;
			m_owned = false;
		}

	protected:
		handle() = default;
		explicit handle(resource_manager* resources) : m_resources(resources) {}

		~handle()
		{
			if (!m_allocation || !m_owned)
			{
				return;
			}

			if (m_resources)
			{
				m_resources->defer_release(m_allocation);
			}
			else
			{
				m_allocation->release();
			}
		}

		// A borrowed allocation is owned elsewhere, so this handle does not release
		// it.
		void adopt(MTL::Allocation* allocation, bool owned = true)
		{
			m_allocation = allocation;
			m_owned = owned;
		}

		MTL::Allocation* allocation() const { return m_allocation; }

		resource_manager* m_resources = nullptr;

	private:
		MTL::Allocation* m_allocation = nullptr;
		bool m_owned = true;
	};

	// The Metal channel order of a guest format, A-R-G-B, composed with the RSX
	// remap vector (GLTexture.cpp:894).
	std::array<MTL::TextureSwizzle, 4> apply_swizzle_remap(const std::array<MTL::TextureSwizzle, 4>& layout, const rsx::texture_channel_remap_t& decoded_remap);

	// Reverse every 16- or 32-bit element in place.  It is the CPU half of the
	// byte-exchange kernel (P-13): a staging buffer that holds guest big-endian
	// words is brought to host order before the GPU reads it.  Callers use it
	// when the kernel is unavailable, so the bytes a blit reads are never wrong
	// (C-16).
	void swap_guest_words(void* data, u64 size, u32 element_size);

	// Every texture (root or view) gets a manager-unique id.  An id is never
	// reused, so a unit's resolved binding can be matched against a retirement
	// without keeping a pointer that the retirement destroys.  C-23: the source
	// lives on the resource manager, because the draw and present sides each own
	// their own retirement ring.

	// The retirement ring that used to live here is now a member of
	// `resource_manager`: the draw and present sides have separate managers, and a
	// view retired by one is never sampled by the other (C-23).

	// One Metal texture.  It is the surface store's image_storage_type, so it is
	// always owned by a std::unique_ptr (HLD-01 §3.3; HLD-02 §3.2).  It is
	// polymorphic because the generic store cross-casts an image to rsx::ref_counted
	// (surface_utils.h:504), and only the most derived object holds that base.
	class texture : public handle
	{
	public:
		explicit texture(resource_manager* resources) : handle(resources)
		{
			m_image = this;
			m_view_id = resources->next_view_id();
		}

		// Stable for the object's life and never reused, so a consumer can keep it
		// after the object is gone.
		u64 view_id() const { return m_view_id; }

		// F-2: a view can still be named by an argument table or an in-flight
		// command buffer when its root dies (a section purge destroys the root),
		// so the root hands the views to the timeline on the way out.
		virtual ~texture() { retire_views(); }

		void assign(MTL::Texture* value) { adopt(value); }

		MTL::Texture* value() const { return static_cast<MTL::Texture*>(allocation()); }

		MTL::ResourceID resource_id() const { return value()->gpuResourceID(); }
		u32 width() const { return static_cast<u32>(value()->width()); }
		u32 height() const { return static_cast<u32>(value()->height()); }
		u32 sample_count() const { return static_cast<u32>(value()->sampleCount()); }
		MTL::PixelFormat pixel_format() const { return value()->pixelFormat(); }
		// The shared descriptor holds the sample count as a u8 (TextureUtils.h:223).
		u8 samples() const { return static_cast<u8>(sample_count()); }

		// The root image of a view, so the generic cache recovers the section's
		// allocation from a swizzled view (texture_cache.h:589).
		texture* image() const { return m_image; }

		// OGL and Metal both swizzle at the view, so no packed map is needed
		// (glutils/image.h:472).
		u32 encoded_component_map() const { return 0u; }

		virtual rsx::format_class format_class() const { return m_format_class; }
		void set_format_class(rsx::format_class format_class) { m_format_class = format_class; }

		// The guest format a section was created for.  The depth conversion needs it
		// to tell a z24s8_float texture from z24s8_uint, because both live in
		// Depth32Float_Stencil8 (N8).
		void set_guest_format(u32 gcm_format) { m_gcm_format = gcm_format; }
		u32 get_guest_format() const { return m_gcm_format; }

		void set_native_component_layout(const std::array<MTL::TextureSwizzle, 4>& layout)
		{
			if (m_native_layout == layout)
			{
				return;
			}

			m_native_layout = layout;
			retire_views();
		}

		// The views may be named by argument tables or command buffers that the GPU
		// has not finished.  Metal 4 retains nothing for them, so hand each view's
		// allocation to the resource timeline instead of destroying it with the
		// map.  The view object itself releases nothing after disown().
		void retire_views()
		{
			for (auto& [key, view] : m_views)
			{
				retire_view(view);
			}

			m_views.clear();

			for (auto& [key, view] : m_format_views)
			{
				retire_view(view);
			}

			m_format_views.clear();
		}

		std::array<MTL::TextureSwizzle, 4> get_native_component_layout() const { return m_native_layout; }

		// The sampled view for one unit's remap (GLTexture.cpp:450).  The view is
		// cached on the root and released with it.
		texture* get_view(const rsx::texture_channel_remap_t& remap);

		// The same image under another pixel format, with the view's channel map.
		// Used for the sRGB sample of a gamma texture (T8).  The view is cached on
		// the object it was asked of and released with it.
		texture* get_format_view(MTL::PixelFormat format);

		// The stencil read of a redirected depth unit (REALISATION.md, "The
		// depth/stencil-as-texture cluster").  Only a depth surface has a castable
		// stencil view, so the base returns null and a sampled view delegates to
		// its root, which is the surface.
		virtual texture* stencil_view();

	private:
		void retire_view(std::unique_ptr<texture>& view);

		texture* m_image = nullptr;
		u64 m_view_id = 0;
		std::unordered_map<u32, std::unique_ptr<texture>> m_views;
		// C-33: one format view per (pixel format, channel map), owned by the root
		// image.  The key is built in get_format_view().
		std::unordered_map<u64, std::unique_ptr<texture>> m_format_views;
		u32 m_gcm_format = 0;
		MTL::TextureSwizzleChannels m_view_channels{};
		bool m_view_channels_set = false;
		std::array<MTL::TextureSwizzle, 4> m_native_layout =
		{
			MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue
		};

	protected:
		rsx::format_class m_format_class = rsx::RSX_FORMAT_CLASS_UNDEFINED;
	};

	// One Metal buffer.  It is the surface store's buffer_object_type.  The guest
	// window covers every guest range, so a DMA buffer object borrows it and records
	// the range instead of owning an allocation (HLD-02 §3.5).
	class buffer : public handle
	{
	public:
		explicit buffer(resource_manager* resources) : handle(resources) {}

		void assign(MTL::Buffer* value) { adopt(value); }

		// A borrowed import is owned by the resource manager, not by this object
		// (the guest window, or a per-block import that a later mapping
		// notification drops).  N34: the handle must not own it either.  Retaining
		// it made ~handle call defer_release, and that path removes the allocation
		// from the persistent residency set, so a DMA buffer that borrowed the
		// guest window evicted every buffer binding.  The caller keeps the import
		// alive through its own lifetime.
		void borrow(MTL::Buffer* value, u32 guest_address, u32 import_offset, u32 length)
		{
			adopt(value, false);
			base_address = guest_address;
			offset_in_buffer = import_offset;
			range_length = length;
		}

		MTL::Buffer* value() const { return static_cast<MTL::Buffer*>(allocation()); }

		// The guest range this object covers (surface_cache_dma.hpp:60,104).
		u32 base_address = 0;
		// N35: the guest address and the offset inside the imported buffer are
		// different numbers.  A no-copy import starts at an offset into the guest
		// window; a per-block import starts at zero in its own buffer.  Mixing
		// them into base_address made a read-back write the wrong guest range.
		u32 offset_in_buffer = 0;
		u32 range_length = 0;

		u32 operator*() const { return range_length; }
	};
}

#endif // RSX_ENABLE_METAL4
