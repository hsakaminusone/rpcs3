#pragma once

#include "MTLArgumentBinds.h"
#include "MTLBlit.h"
#include "MTLCommandRecorder.h"
#include "MTLHandles.h"
#include "MTLInstrumentation.h"
#include "MTLSurface.h"

#ifdef RSX_ENABLE_METAL4

#include "../Common/texture_cache.h"
#include "../Common/TextureUtils.h"

#include "util/logs.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace mtl
{
	class cached_texture_section;
	class texture_cache;

	struct texture_cache_traits
	{
		using commandbuffer_type      = mtl::command_recorder&;
		using section_storage_type    = mtl::cached_texture_section;
		using texture_cache_type      = mtl::texture_cache;
		using texture_cache_base_type = rsx::texture_cache<mtl::texture_cache, mtl::texture_cache_traits>;
		using image_resource_type     = mtl::texture*;
		using image_view_type         = mtl::texture*;
		using image_storage_type      = mtl::texture;
		using texture_format          = MTL::PixelFormat;
		using viewable_image_type     = mtl::texture*;

		// Metal has no feedback-loop primitive, so a bound render target that is
		// sampled by the same draw must be copied before it can be read.
		static constexpr bool requires_feedback_loop_copy = true;

		// Apple Silicon uses 16 KB host pages, so a 4 KB guest unit can share
		// its page with a neighbour.  A section that does not cover whole host
		// pages takes hash protection instead of a page lock.
		static constexpr bool requires_page_aligned_protection = true;
	};

	// The host extent of a guest texture.  Metal requires at least one texel and
	// one mip level.  A guest field can be zero (an unused unit, or a register that
	// was never written); a zero-extent texture has no texels, so the smallest
	// legal host texture samples the same value.  A cube face is square, and the
	// RSX face size is the width field, so the height follows the width.  The mip
	// count is capped at the chain the extent can hold.  This is the RSX model,
	// not a Metal workaround: the guest cannot describe a smaller texture or a
	// longer chain.
	struct texture_extent
	{
		u16 width = 1;
		u16 height = 1;
		u16 depth = 1;
		u8 mipmaps = 1;
	};

	texture_extent normalize_texture_extent(MTL::TextureType type, u16 width, u16 height, u16 depth, u8 mipmaps);

	// One mip level of a host texture, sized the way a Metal copy call expects:
	// width/height/depth are texels, row_bytes/rows are the storage extent.  A DXT
	// level is stored in whole four-by-four blocks, so a level smaller than one
	// block still occupies one block and a non-multiple-of-four extent rounds up.
	// The shared layout builder rounds the same way
	//.
	struct texture_level_extent
	{
		u32 width = 1;
		u32 height = 1;
		u32 depth = 1;
		u32 row_bytes = 0;
		u32 rows = 0;
	};

	texture_level_extent get_texture_level_extent(MTL::TextureType type, u32 width, u32 height, u32 depth, u32 level, u32 block_size, bool compressed);

	// The sub-rectangle a CPU readback copies out of one texture, and the byte
	// offset of the same rectangle in the guest-pitch staging buffer.  A guest
	// offset is byte-addressed; for a compressed format it divides into blocks,
	// so the texel origin Metal takes is the block origin times the block edge.
	struct texture_readback_region
	{
		u32 x = 0;
		u32 y = 0;
		u32 width = 0;
		u32 height = 0;
		u32 byte_offset = 0;
	};

	texture_readback_region get_texture_readback_region(u32 width, u32 height, u32 pitch, u32 block_size, bool compressed, u32 byte_offset, u32 tail);

	class cached_texture_section : public rsx::cached_texture_section<mtl::cached_texture_section, mtl::texture_cache_traits>
	{
		using baseclass = rsx::cached_texture_section<mtl::cached_texture_section, mtl::texture_cache_traits>;
		friend baseclass;

		texture* vram_texture = nullptr;
		std::unique_ptr<texture> managed_texture;

		// The flush readback target.  A Metal 4 command buffer has no blit encoder, so
		// the GPU-to-CPU copy is a compute pass over a shared buffer.
		std::unique_ptr<buffer> m_staging;

		// The recorder that encoded the staging copy.  The readback waits on it, so
		// the CPU never reads a copy the GPU has not written.
		command_recorder* m_readback_cmd = nullptr;
		// The completion value the copy's own commit will signal.  The copy is
		// committed at encode time, so the map waits for this copy alone rather
		// than for every draw the open buffer holds after it.
		u64 m_readback_value = 0;
		// The queue epoch the copy was recorded in.  A queue recovery advances
		// the completion event past the dropped commit, so the value alone
		// cannot tell a finished copy from a discarded one; an epoch mismatch
		// at flush time means the copy never ran.
		u32 m_readback_epoch = 0;
		// One stale-read-back line per recorded copy.
		bool m_readback_stale_logged = false;
		// The copy is in the open buffer and no commit has happened since it
		// was recorded.  A speculative read-back that no map follows never commits.
		bool m_readback_committed = false;

		// Fallback: the GPU exchange can be unavailable (a missing shuffle
		// kernel).  The copy's bytes are only valid after the read-back wait, so
		// the deferred CPU exchange is recorded here and applied in
		// map_synchronized.
		u32 m_deferred_swap_offset = 0;
		u64 m_deferred_swap_length = 0;
		u32 m_deferred_swap_element = 0;

		// A read-back whose guest layout needs a CPU transform (depth/
		// stencil packing, packed colour, R6G5B5) copies into this shared plane
		// and leaves the transform for map_synchronized.  The previous code
		// committed and waited inside copy_texture, which stalled the RSX thread
		// for the whole open buffer.
		enum class readback_encode : u8
		{
			none,
			depth,
			packed16,
			r6g5b5,
		};

		std::unique_ptr<buffer> m_readback_plane;
		// One line per (format, width, height) whose scaled read-back could
		// not be made.  The section lives across flushes, so the latch does too.
		mutable std::unordered_set<u64> m_scaled_copy_failures;
		u64 m_readback_plane_capacity = 0;
		readback_encode m_readback_encode = readback_encode::none;
		u32 m_readback_encode_dst = 0;
		u32 m_readback_encode_width = 0;
		u32 m_readback_encode_height = 0;
		u32 m_readback_encode_pitch = 0;
		u32 m_readback_encode_format = 0;
		u32 m_readback_encode_bpp = 0;
		u32 m_readback_stencil_offset = 0;
		u32 m_readback_stencil_pitch = 0;

		// The shared plane a transformed read-back copies through.  Flushes
		// the previous deferred read-back first if the plane has to be re-sized.
		buffer* readback_plane(command_recorder& cmd, u64 bytes);

		// Give this section's staging and plane buffers back to the cache
		// pool when no copy can still write them (`completed`), or release
		// them through the timeline when one can.  A timed-out read-back
		// leaves its copy in flight, so its buffers must never re-enter the
		// pool where another section could borrow and overwrite them.
		void release_readback_buffers(bool completed);

		// Borrow a staging buffer of at least `bytes` from the cache pool,
		// allocating directly when the cache is unreachable.
		std::unique_ptr<buffer> acquire_readback_staging(command_recorder& cmd, u64 bytes);

		// Apply the pending CPU transform after its copy's wait.  Called by the
		// map and by readback_plane when a second read-back arrives early.
		void apply_deferred_encode();
		bool flush_deferred_readback();

		// Commit the copy as its own completion unit and record the value the
		// map will wait for.  Called at the end of each copy branch, after the
		// encode, so nothing the frame records afterwards shares the wait.
		void publish_readback(command_recorder& cmd);

		// `publish_readback` records the value the open buffer will signal
		// but does not commit it.  A speculative read-back (one no guest read
		// follows) therefore costs nothing.  This commits only if the copy is
		// still in the open buffer, and the map calls it right before waiting.
		void ensure_readback_committed();

		MTL::PixelFormat format = MTL::PixelFormat::PixelFormatBGRA8Unorm;

	public:
		using baseclass::cached_texture_section;

		void create(u16 w, u16 h, u16 depth, u16 mipmaps, texture* image, u32 rsx_pitch, bool managed)
		{
			ensure(!exists() || !is_managed() || vram_texture == image);

			// EXCISE-BEGIN surface-diag
			if (rsx::surface_diag::enabled() &&
				context == rsx::texture_upload_context::framebuffer_storage &&
				vram_texture != image)
			{
				const u64 old_surface = reinterpret_cast<u64>(vram_texture);
				const u32 base = get_section_range().valid() ? get_section_range().start : 0;

				rsx::surface_diag::record(rsx::surface_diag::event_kind::bind,
					reinterpret_cast<u64>(image), base, 0,
					static_cast<u32>(old_surface), is_locked(), false);

				if (auto incoming = static_cast<surface*>(image))
				{
					incoming->diag_note(rsx::surface_diag::event_kind::bind, static_cast<u32>(old_surface));
				}

				if (auto outgoing = static_cast<surface*>(vram_texture))
				{
					outgoing->diag_note(rsx::surface_diag::event_kind::bind, static_cast<u32>(reinterpret_cast<u64>(image)));
				}
			}
			// EXCISE-END surface-diag

			// In-place image swap on a section that is still locked (,
			// ).  This is how a protected framebuffer section takes a
			// new surface - a clone, or the same address rebound as depth/colour.  The
			// outgoing surface gives the lock up and the incoming one takes it, so a
			// flush can never read an attachment whose lock was silently dropped.
			if (vram_texture && vram_texture != image && !managed_texture && get_protection() == utils::protection::no)
			{
				static_cast<surface*>(vram_texture)->on_swap_out();

				if (!managed)
				{
					static_cast<surface*>(image)->on_swap_in(is_locked());
				}
			}

			vram_texture = image;

			if (managed)
			{
				managed_texture.reset(vram_texture);
			}
			else
			{
				ensure(!managed_texture);
			}

			flushed = false;
			synchronized = false;
			sync_timestamp = 0ull;
			m_deferred_swap_element = 0;

			ensure(rsx_pitch);

			this->rsx_pitch = rsx_pitch;
			this->width = w;
			this->height = h;
			this->real_pitch = 0;
			this->depth = depth;
			this->mipmaps = mipmaps;

			format = image->pixel_format();
			image->set_guest_format(get_gcm_format());

			baseclass::on_section_resources_created();
		}

		// The framebuffer path.  lock_memory_region_impl forwards the surface as the
		// extra argument, because the surface holds the depth
		// or colour format the section cannot recover from the image alone.
		void create(u16 w, u16 h, u16 depth, u16 mipmaps, texture* image, u32 rsx_pitch, bool managed, const surface* surf)
		{
			set_gcm_format(surf->get_gcm_format());
			create(w, h, depth, mipmaps, image, rsx_pitch, managed);
			format = surf->pixel_format();

			// Mirror VK's framebuffer section flag.  The Metal uploader does
			// not read this field today, but setting it keeps the section's
			// contract identical to VK's, so a future shared flush path cannot
			// silently swap (or fail to swap) this surface.
			pack_unpack_swap_bytes = surf->is_depth_surface() ||
			                         rsx::get_compatible_gcm_format(surf->get_surface_color_format()).second;
		}

		void set_dimensions(u32 width, u32 height, u32 /*depth*/, u32 pitch)
		{
			this->width = static_cast<u16>(width);
			this->height = static_cast<u16>(height);
			rsx_pitch = pitch;
		}

		void set_format(MTL::PixelFormat new_format) { format = new_format; }
		MTL::PixelFormat get_format() const { return format; }

		// The guest word order a writeback has to restore.  The flag lives in
		// the shared section, which keeps it protected like the other layout state.
		void set_unpack_swap_bytes(bool swap_bytes) { pack_unpack_swap_bytes = swap_bytes; }

		void copy_texture(command_recorder& cmd, bool miss);

		void* map_synchronized(u32 offset, u32 size);

		void finish_flush() {}

		void destroy()
		{
			// EXCISE-BEGIN surface-diag
			if (rsx::surface_diag::enabled() &&
				context == rsx::texture_upload_context::framebuffer_storage &&
				vram_texture)
			{
				static_cast<surface*>(vram_texture)->diag_note(rsx::surface_diag::event_kind::destroy_section);

				rsx::surface_diag::record(rsx::surface_diag::event_kind::destroy_section,
					reinterpret_cast<u64>(vram_texture),
					get_section_range().valid() ? get_section_range().start : 0,
					0, 0, is_locked(), false);
			}
			// EXCISE-END surface-diag

			if (!is_locked() && !m_staging && vram_texture == nullptr && !managed_texture &&
				!m_readback_cmd && m_readback_encode == readback_encode::none)
			{
				return;
			}

			// A deferred read-back may still be in flight into m_staging or
			// m_readback_plane, and the section is being discarded.  Drop the
			// transform and release both buffers; their handles defer the actual
			// release until the ring is idle, so the copy still has valid memory.
			// Clearing the encode is essential: the section object is reused
			// and a stale
			// encode would later run apply_deferred_encode() against the staging
			// this destroy just freed.
			const bool readback_pending = m_readback_cmd || m_readback_encode != readback_encode::none;

			if (readback_pending)
			{
				m_readback_cmd = nullptr;
				m_readback_value = 0;
				m_readback_epoch = 0;
				m_readback_stale_logged = false;
				m_readback_committed = false;
				m_readback_encode = readback_encode::none;
			}

			m_deferred_swap_element = 0;

			// A pending copy can still write these buffers, so they take the
			// timeline release; a completed one returns to the pool for the
			// next section that needs its size.
			release_readback_buffers(!readback_pending);
			managed_texture.reset();
			vram_texture = nullptr;

			baseclass::on_section_resources_destroyed();
		}

		void sync_surface_memory(const rsx::simple_array<cached_texture_section*>& surfaces)
		{
			auto* rtt = static_cast<surface*>(vram_texture);
			rtt->sync_tag();

			for (auto& s : surfaces)
			{
				rtt->inherit_surface_contents(static_cast<surface*>(s->vram_texture));
			}
		}

		bool exists() const { return vram_texture != nullptr; }
		bool is_managed() const { return !exists() || managed_texture != nullptr; }

		texture* get_view(const rsx::texture_channel_remap_t& remap) { return vram_texture->get_view(remap); }
		texture* get_raw_texture() const { return managed_texture.get(); }

		// Only called for framebuffer_storage sections, so vram_texture is a surface.
		surface* get_render_target() const { return static_cast<surface*>(vram_texture); }

		bool is_depth_texture() const
		{
			return format == MTL::PixelFormat::PixelFormatDepth16Unorm ||
				format == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8 ||
				format == MTL::PixelFormat::PixelFormatDepth32Float;
		}
	};

	// Index of the smallest pooled read-back buffer that fits `bytes`, or
	// the pool size when none fits.  The smallest fit keeps the large buffers
	// available for the large read-backs that need them.
	inline usz readback_pool_pick(std::span<const u64> lengths, u64 bytes)
	{
		usz best = lengths.size();

		for (usz i = 0; i < lengths.size(); ++i)
		{
			if (lengths[i] >= bytes && (best == lengths.size() || lengths[i] < lengths[best]))
			{
				best = i;
			}
		}

		return best;
	}

	class texture_cache : public rsx::texture_cache<mtl::texture_cache, mtl::texture_cache_traits>
	{
	private:
		using baseclass = rsx::texture_cache<mtl::texture_cache, mtl::texture_cache_traits>;
		friend baseclass;

		struct temporary_texture : public texture, public rsx::ref_counted
		{
			u64 properties_encoding = 0;
			// The heap span the driver allocated for this image.  The pool
			// byte cap sums these instead of estimating four bytes a pixel.
			u64 bytes = 0;

			explicit temporary_texture(resource_manager* resources) : texture(resources) {}
		};

		std::vector<std::unique_ptr<temporary_texture>> m_temporary_surfaces;

		// Shared buffers borrowed by sections for one read-back at a time.
		// A section used to keep the largest staging and plane buffers it
		// ever needed for as long as it lived in the cache, so the retained
		// total grew with every distinct section.  Buffers now return here
		// when their read-back completes and are borrowed again by whichever
		// section needs the size next; past the cap the return releases the
		// buffer instead, so the pool itself stays bounded.
		std::vector<std::unique_ptr<buffer>> m_readback_buffer_pool;
		u64 m_readback_pool_bytes = 0;
		bool m_readback_pool_alive = true;
		// Scaled by the device memory tier at renderer init (see the setter
		// below); the base sizes are the small tier's.
		u64 m_max_readback_pool_bytes = 32u << 20;
		u64 m_max_cached_image_bytes = 64u << 20;

	public:
		void set_memory_tier_multiplier(u32 multiplier)
		{
			multiplier = std::max(multiplier, 1u);
			m_max_readback_pool_bytes = (32ull << 20) * multiplier;
			m_max_cached_image_bytes = (64ull << 20) * multiplier;
		}

	private:

		// The pool is consulted for every temporary view, and a linear
		// walk of up to 256 entries was paid per lookup.  The entries are indexed
		// by their property encoding; the vector stays the owner (its order drives
		// the trim) and the index is kept in step with it.
		std::unordered_multimap<u64, temporary_texture*> m_temporary_index;

		// Scaled read-backs used to allocate a private image per call.  The image
		// only needs to outlive the copies encoded into the current queue, so a
		// small cache keyed by shape and format reuses it; work on one queue is
		// ordered, so a later scale cannot overtake the earlier copy.
		struct readback_helper
		{
			std::unique_ptr<texture> image;
			MTL::PixelFormat format = MTL::PixelFormat::PixelFormatInvalid;
			u32 width = 0;
			u32 height = 0;
		};
		std::vector<readback_helper> m_readback_helpers;
		// One line per refused source/destination format pair, not one per
		// draw.  A refusal persists for the session, so repeating it is a log storm.
		mutable std::unordered_set<u64> m_scale_refusals;
		// One line per (format, width, height) whose allocation failed, so a
		// title that exhausts an 8 GB machine does not print for every draw.
		std::unordered_set<u64> m_failed_allocations;
		const u32 max_cached_image_pool_size = 256;

		// The pending cyclic-reference barrier.  The sampler resolves before the
		// consuming pass opens, so the request crosses the pass boundary as a flag.
		bool m_texture_barrier_requested = false;

		// The device decides whether a DXT source is BC or expanded BGRA8.  The
		// renderer sets this once, after the resource layer knows the capability.
		bool m_supports_bc = true;

		// The built-in scaled copy the guest's 2D engine transfers run on
		//.  The renderer binds it once; a cache with no blitter declines
		// every transfer, which is the CPU path this backend used before.
		mtl::blitter m_blitter;

	public:
		// CPU-only teardown of the guest page protections.  A lost device leaves
		// these sections with no renderer to flush them, so the next guest write
		// must not fault forever; see the device-loss path in MTLGSRender.
		void unprotect_all_cpu()
		{
			std::lock_guard lock(m_cache_mutex);
			m_storage.unprotect_all();
		}

		// The sections outlive this class's own members in destruction order
		// (the storage is a base member), so the pool stops accepting returns
		// once destruction begins; late returns take the timeline release.
		~texture_cache()
		{
			m_readback_pool_alive = false;
		}

		// Bytes the section storage currently holds, for the pressure
		// handler's freed-fraction measurement.
		u64 memory_in_use() const { return m_storage.memory_in_use(); }

		// A cached read-back image of the requested shape, created on first use.
		// The section's read-back runs on the RSX thread and the images are only
		// named by copies on that queue, so reuse is ordered.
		texture* acquire_readback_helper(command_recorder& cmd, MTL::PixelFormat format, u32 width, u32 height);

		// Borrow a shared read-back buffer of at least `bytes` from the pool,
		// or allocate one when nothing pooled fits.  The caller checks the
		// buffer's value before use, as with a direct allocation.
		std::unique_ptr<buffer> acquire_readback_buffer(command_recorder& cmd, u64 bytes);

		// Return a borrowed buffer whose read-back has completed.  Past the
		// pool cap the buffer is released through its handle instead.
		void release_readback_buffer(std::unique_ptr<buffer> staging);

		void set_bc_texture_support(bool supported) { m_supports_bc = supported; }
		void set_blitter(blit_pass* pass, constants_heap* constants);

	private:
		void clear()
		{
			baseclass::clear();
			m_temporary_surfaces.clear();
			m_temporary_index.clear();
			m_readback_buffer_pool.clear();
			m_readback_pool_bytes = 0;
		}

		static u64 encode_properties(MTL::PixelFormat format, MTL::TextureType type, u16 width, u16 height, u16 depth, u8 mipmaps)
		{
			ensure(((width | height) & ~0x3fff) == 0, "Image dimensions are too large - lower your resolution scale.");
			ensure(depth >= 1 && depth <= 512);
			ensure(mipmaps <= 13);

			return (static_cast<u64>(width) << 0) |
				(static_cast<u64>(height) << 14) |
				(static_cast<u64>(depth - 1) << 28) |
				(static_cast<u64>(mipmaps) << 37) |
				(static_cast<u64>(type) << 41) |
				(static_cast<u64>(format) << 45);
		}

		texture* create_image(command_recorder& cmd, MTL::PixelFormat format, MTL::TextureType type, u16 width, u16 height, u16 depth, u8 mipmaps)
		{
			MTL::TextureDescriptor* descriptor = make_descriptor(format, type, width, height, depth, mipmaps);

			auto* result = new texture(&cmd.resources());
			result->assign(cmd.resources().new_texture(descriptor, MTL::StorageModePrivate));

			if (!result->value())
			{
				// An allocation that fails on an 8 GB machine used to crash
				// later at every use of the nil image.  Trim the cache and retry
				// once before reporting the failure to the shared cache.
				handle_memory_pressure(rsx::problem_severity::severe);
				result->assign(cmd.resources().new_texture(descriptor, MTL::StorageModePrivate));

				if (!result->value())
				{
					const u64 key = (static_cast<u64>(width) << 32) | (static_cast<u64>(height) << 8) | static_cast<u64>(format);
					if (m_failed_allocations.insert(key).second)
					{
						rsx_log.error("Metal 4: a %ux%u texture (format %u, %u mips) could not be allocated", width, height, static_cast<u32>(format), static_cast<u32>(mipmaps));
					}

					descriptor->release();
					delete result;
					return nullptr;
				}
			}

			descriptor->release();
			return result;
		}

	public:
		// The guest's texture dimension to Metal's texture type.  Exposed for the
		// GPU-free contract tests, because the mapping is a *contract with the
		// shader*: the guest's program declares the texture with a GLSL type
		// (`texture1D`, `texture2D`, `texture3D`, `textureCube`), and Metal
		// matches the bound resource against that declaration.
		//
		// A 1-D guest texture therefore needs a 1-D host texture.  With a 2-D
		// texture bound to a `texture1D` read the read is a type mismatch and
		// returns undefined data, and the presenter blit — the only draw in the
		// frame that samples a 1-D texture — replaces all three colour channels
		// with it, which is how the blit came to store black.
		static MTL::TextureType get_texture_type(rsx::texture_dimension_extended type)
		{
			switch (type)
			{
			case rsx::texture_dimension_extended::texture_dimension_1d:
				return MTL::TextureType1D;
			case rsx::texture_dimension_extended::texture_dimension_cubemap:
				return MTL::TextureTypeCube;
			case rsx::texture_dimension_extended::texture_dimension_3d:
				return MTL::TextureType3D;
			default:
				return MTL::TextureType2D;
			}
		}

		// Pure descriptor construction, exposed for the GPU-free contract tests.
		static MTL::TextureDescriptor* make_descriptor(MTL::PixelFormat format, MTL::TextureType type, u16 width, u16 height, u16 depth, u8 mipmaps)
		{
			const texture_extent extent = normalize_texture_extent(type, width, height, depth, mipmaps);

			// A cube arrives as six faces in the RSX depth field.  Metal takes those
			// faces through the upload slice, so the descriptor depth of one is the
			// expected form and is not a corrected illegal request.
			const bool cube_face_extent = type == MTL::TextureTypeCube && depth == 6 &&
				extent.depth == 1 && extent.height == extent.width;

			if (!cube_face_extent && (extent.width != width || extent.height != height || extent.depth != depth || extent.mipmaps != mipmaps))
			{
				// The first few reports name the guest state; a title can hit this
				// every frame, so the latch is bounded.
				static std::atomic<u32> reports{0};
				if (reports.fetch_add(1, std::memory_order_relaxed) < 8)
				{
					rsx_log.error("Metal 4: texture descriptor %ux%ux%u with %u mips is not legal; using %ux%ux%u with %u mips (type %u, format %u)",
						width, height, depth, mipmaps, extent.width, extent.height, extent.depth, extent.mipmaps,
						static_cast<u32>(type), static_cast<u32>(format));
				}
			}

			MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
			descriptor->setTextureType(type);
			descriptor->setPixelFormat(format);
			descriptor->setWidth(extent.width);
			descriptor->setHeight(extent.height);
			descriptor->setDepth(type == MTL::TextureType3D ? extent.depth : 1);
			// A cube has six faces but one array slice.  Metal rejects
			// arrayLength 6 with "MTLTextureTypeCube requires that arrayLength is 1"
			// in validateWithDevice; the six faces are addressed through the
			// slice argument of the upload and copy calls.
			descriptor->setArrayLength(1);
			descriptor->setMipmapLevelCount(extent.mipmaps);
			descriptor->setSampleCount(1);
			// Render-target usage is what lets the built-in blitter draw into a
			// temporary (the resample and the mip/slice/cube generators).  It is
			// a usage bit, not a format: Metal accepts it for
			// every format the cache creates, compressed ones included, and a
			// texture only becomes a pass's attachment when a transfer asks for it.
			//
			// Neither view this cache takes needs PixelFormatView: the channel
			// swizzle keeps the pixel format, and Apple
			// states that an sRGB conversion is not a component-layout change and
			// must not set the flag ("Don't set PixelFormatView if all you need is
			// components swizzle or sRGB conversion", WWDC21 10153).  The flag also
			// disables lossless compression on Apple GPUs, so a texture that never
			// changes its component layout keeps it off.
			descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
			return descriptor;
		}

	private:
		std::array<MTL::TextureSwizzle, 4> get_component_mapping(u32 gcm_format, rsx::component_order flags) const
		{
			switch (gcm_format)
			{
			case CELL_GCM_TEXTURE_DEPTH24_D8:
			case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
			case CELL_GCM_TEXTURE_DEPTH16:
			case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
				return { MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed };
			default:
				break;
			}

			switch (flags)
			{
			case rsx::component_order::native:
				return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
			case rsx::component_order::swapped_native:
				return { MTL::TextureSwizzleBlue, MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen };
			default:
				return get_texture_component_layout(gcm_format);
			}
		}

		// The upload helper.  It is not the base's sampled-image resolver
		// which this class must keep reachable by name.
		void upload_texture_data(command_recorder& cmd, texture* dst, u32 gcm_format, bool is_swizzled, const std::vector<rsx::subresource_layout>& layouts) const;

		// A Metal texture's contents are undefined until something writes them, so
		// a level that no upload covers keeps whatever the previous occupant of the
		// address left behind.  The OpenGL reference clears a reused image that is
		// not uploaded wholly from the CPU and the
		// Vulkan reference wipes the image when the create flags ask for it
		// Metal has neither, so the levels that no
		// upload covers are cleared here.  The clear is a blit of a zeroed buffer
		// over the level, because Metal 4 has no texture clear.
		void clear_texture(command_recorder& cmd, const texture* image, u32 gcm_format, u8 first_level, u8 level_count, u32 fill_word = 0) const;

		void initialize_subresource_from_memory(command_recorder& cmd, texture* dst, const deferred_subresource& desc, rsx::texture_dimension_extended type) const
		{
			upload_texture_data(cmd, dst, desc.gcm_format, desc.swizzled, rsx::get_subresources_layout(desc, type));
		}

		texture* create_temporary_subresource_impl(command_recorder& cmd, texture* src, MTL::PixelFormat format, MTL::TextureType dst_type, u32 gcm_format,
			u16 width, u16 height, u16 depth, u8 mipmaps, const rsx::texture_channel_remap_t& remap, const copy_region_descriptor* copy = nullptr);

		void copy_transfer_regions_impl(command_recorder& cmd, texture* dst_image, const rsx::simple_array<copy_region_descriptor>& sources) const;

		texture* get_template_from_collection_impl(const rsx::simple_array<copy_region_descriptor>& sections_to_transfer) const
		{
			if (sections_to_transfer.size() == 1) [[likely]]
			{
				return sections_to_transfer.front().src;
			}

			texture* result = nullptr;
			for (const auto& section : sections_to_transfer)
			{
				if (!section.src)
				{
					continue;
				}

				if (!result)
				{
					result = section.src;
					continue;
				}

				if (result->get_native_component_layout() != section.src->get_native_component_layout())
				{
					// Mixing native layouts needs a compute pass that does not exist yet.
					return nullptr;
				}
			}

			return result;
		}

	protected:
		texture* create_temporary_subresource_view(command_recorder& cmd, const deferred_subresource& desc) override
		{
			ensure(desc.sections_to_copy.size() == 1);
			const auto& section = desc.sections_to_copy.front();
			return create_temporary_subresource_impl(
				cmd, section.src,
				MTL::PixelFormat::PixelFormatInvalid,
				MTL::TextureType2D, desc.gcm_format,
				desc.width, desc.height, 1, 1,
				desc.remap,
				&section);
		}

		texture* generate_cubemap_from_images(command_recorder& cmd, const deferred_subresource& desc) override
		{
			auto* _template = get_template_from_collection_impl(desc.sections_to_copy);
			auto* result = create_temporary_subresource_impl(cmd, _template, MTL::PixelFormat::PixelFormatInvalid, MTL::TextureTypeCube, desc.gcm_format,
				desc.width, desc.height, 1, desc.exact_mip_count(), desc.remap);

			// TODO(excise): level 5; a fresh temporary keeps whatever the pool is holding.
			// Vulkan clears to black before the copies; otherwise the faces or levels the
			// copies do not cover go to the shader as heap garbage.
			if (!desc.force_bg_load)
			{
				clear_texture(cmd, result->image(), desc.gcm_format, 0,
					static_cast<u8>(result->image()->value()->mipmapLevelCount()), 0);
			}

			if (desc.force_bg_load)
			{
				initialize_subresource_from_memory(cmd, result->image(), desc, rsx::texture_dimension_extended::texture_dimension_cubemap);
			}

			copy_transfer_regions_impl(cmd, result->image(), desc.sections_to_copy);
			return result;
		}

		texture* generate_3d_from_2d_images(command_recorder& cmd, const deferred_subresource& desc) override
		{
			auto* _template = get_template_from_collection_impl(desc.sections_to_copy);
			auto* result = create_temporary_subresource_impl(cmd, _template, MTL::PixelFormat::PixelFormatInvalid, MTL::TextureType3D, desc.gcm_format,
				desc.width, desc.height, desc.depth, desc.exact_mip_count(), desc.remap);

			// TODO(excise): level 5; a fresh temporary keeps whatever the pool is holding.
			// Vulkan clears to black before the copies; otherwise the faces or levels the
			// copies do not cover go to the shader as heap garbage.
			if (!desc.force_bg_load)
			{
				clear_texture(cmd, result->image(), desc.gcm_format, 0,
					static_cast<u8>(result->image()->value()->mipmapLevelCount()), 0);
			}

			if (desc.force_bg_load)
			{
				initialize_subresource_from_memory(cmd, result->image(), desc, rsx::texture_dimension_extended::texture_dimension_3d);
			}

			copy_transfer_regions_impl(cmd, result->image(), desc.sections_to_copy);
			return result;
		}

		texture* generate_atlas_from_images(command_recorder& cmd, const deferred_subresource& desc) override
		{
			auto* _template = get_template_from_collection_impl(desc.sections_to_copy);
			auto* result = create_temporary_subresource_impl(cmd, _template, MTL::PixelFormat::PixelFormatInvalid, MTL::TextureType2D, desc.gcm_format,
				desc.width, desc.height, 1, 1, desc.remap);

			// TODO(excise): level 5; a fresh temporary keeps whatever the pool is holding.
			// Vulkan clears to black before the copies; otherwise the faces or levels the
			// copies do not cover go to the shader as heap garbage.
			if (!desc.force_bg_load)
			{
				clear_texture(cmd, result->image(), desc.gcm_format, 0,
					static_cast<u8>(result->image()->value()->mipmapLevelCount()), 0);
			}

			if (desc.force_bg_load)
			{
				initialize_subresource_from_memory(cmd, result->image(), desc, rsx::texture_dimension_extended::texture_dimension_2d);
			}

			copy_transfer_regions_impl(cmd, result->image(), desc.sections_to_copy);
			return result;
		}

		texture* generate_2d_mipmaps_from_images(command_recorder& cmd, const deferred_subresource& desc) override
		{
			const auto mipmaps = ::narrow<u8>(desc.sections_to_copy.size());
			auto* _template = get_template_from_collection_impl(desc.sections_to_copy);
			auto* result = create_temporary_subresource_impl(cmd, _template, MTL::PixelFormat::PixelFormatInvalid, MTL::TextureType2D, desc.gcm_format,
				desc.width, desc.height, 1, mipmaps, desc.remap);

			// TODO(excise): level 5; a fresh temporary keeps whatever the pool is holding.
			// Vulkan clears to black before the copies; otherwise the faces or levels the
			// copies do not cover go to the shader as heap garbage.
			if (!desc.force_bg_load)
			{
				clear_texture(cmd, result->image(), desc.gcm_format, 0,
					static_cast<u8>(result->image()->value()->mipmapLevelCount()), 0);
			}

			if (desc.force_bg_load)
			{
				initialize_subresource_from_memory(cmd, result->image(), desc, rsx::texture_dimension_extended::texture_dimension_2d);
			}

			copy_transfer_regions_impl(cmd, result->image(), desc.sections_to_copy);
			return result;
		}

		void release_temporary_subresource(texture* view) override
		{
			for (auto& e : m_temporary_surfaces)
			{
				if (e.get() == view->image())
				{
					e->release();
					return;
				}
			}
		}

		void update_image_contents(command_recorder& cmd, texture* dst, const deferred_subresource& desc) override
		{
			copy_transfer_regions_impl(cmd, dst, desc.sections_to_copy);
		}

		cached_texture_section* create_new_texture(command_recorder& cmd, const utils::address_range32& rsx_range, u16 width, u16 height, u16 depth, u16 mipmaps, u32 pitch,
			u32 gcm_format, rsx::texture_upload_context context, rsx::texture_dimension_extended type, bool swizzled, rsx::component_order swizzle_flags, rsx::flags32_t /*flags*/) override
		{
			// EXCISE-BEGIN texture-poison-state
			// TODO(excise): level 5; MTL_PROBE_VARIANT=poison.  The creating guest address keys the fill word, so the
			// delivered frame and the log agree on which allocation an unwritten image belongs to.
			const bool diagnostic_poison = probe::variant("poison");
			const u32 diagnostic_poison_word = diagnostic_poison ? probe::poison_word(rsx_range.start) : 0;
			// EXCISE-END texture-poison-state
			const rsx::image_section_attributes_t search_desc = { .gcm_format = gcm_format, .width = width, .height = height, .depth = depth, .mipmaps = mipmaps };
			const bool allow_dirty = (context != rsx::texture_upload_context::framebuffer_storage);
			auto& cached = *find_cached_texture(rsx_range, search_desc, true, true, allow_dirty);
			ensure(!cached.is_locked());

			texture* image = nullptr;
			if (cached.exists())
			{
				// Try and reuse this image data. It is very likely to match our needs.
				image = cached.get_raw_texture();

				// The reused allocation has to fit the new section, and the host image
				// is never resized or reformatted.  A section that is re-created with
				// another extent, another format or a longer mip chain therefore
				// keeps the old allocation, and the upload then writes through a
				// texture that cannot hold it: the levels the old image does not have
				// are dropped (upload_texture_data skips a level the image lacks) and
				// the ones it does have keep the previous texture's content.  The
				// Vulkan reference discards the image on a type or depth mismatch
				// this test is the same idea with
				// the extent, the format and the mip chain added.
				// The host allocation is created from the normalised extent, so the
				// reuse test compares against that extent rather than the raw guest
				// fields.  A 3-D section keeps its depth, a cube face is square, a
				// zero field becomes one texel, and the mip chain is capped.  A raw
				// comparison against the guest mip count rebuilt a legal capped
				// chain every time, and ignoring depth reused a volume of another
				// size.
				const MTL::PixelFormat wanted_format = get_texture_format(gcm_format, m_supports_bc);
				const MTL::TextureType wanted_type = get_texture_type(type);
				const texture_extent wanted_extent = normalize_texture_extent(wanted_type, width, height, depth, static_cast<u8>(mipmaps));
				const bool fits =
					image &&
					cached.get_image_type() == type &&
					image->pixel_format() == wanted_format &&
					image->width() == wanted_extent.width &&
					image->height() == wanted_extent.height &&
					static_cast<u32>(image->value()->depth()) == wanted_extent.depth &&
					image->value()->mipmapLevelCount() == wanted_extent.mipmaps;

				if (!fits)
				{
					// TODO(excise): level 2; the reuse path kept the old allocation
					// only when the type matched, without looking at the new size.
					MTL_PROBE_LATCH(2, "texture/reuse rejected");
					// The image does not fit, discard it.
					cached.destroy();
					image = nullptr;
				}
				else
				{
					ensure(cached.is_managed());

					// TODO(excise): level 2; what the reused allocation actually
					// holds.  The RSX re-creates a section whenever the guest
					// re-describes the same address, and the reused host image is
					// never resized or reformatted, so a section re-created larger
					// (or with a longer mip chain) keeps the old allocation and the
					// upload then writes through a texture that cannot hold it.
					MTL_PROBE_LATCH(2, "texture/reuse");
					cached.set_dimensions(width, height, depth, pitch);
					cached.set_format(image->pixel_format());

					// A section that is not uploaded wholly from the CPU keeps the
					// content of the image that held the address before, and a Metal
					// image that was never rendered into is not even zeroed.  The
					// OpenGL reference clears the reused image in exactly this case
					// so the reuse clears it here.
					if (context != rsx::texture_upload_context::shader_read)
					{
						// TODO(excise): level 2; a reused image that no upload covers.
						MTL_PROBE_LATCH(2, "texture/reuse cleared");
						u32 clear_word = 0;

						// EXCISE-BEGIN texture-reuse-poison
						clear_word = diagnostic_poison ? diagnostic_poison_word : 0;

						if (diagnostic_poison)
						{
							MTL_NOTE(2, "Metal 4: poison texture reuse, address 0x%x, %ux%ux%u, %u mips, fmt 0x%x, word 0x%08x",
								rsx_range.start, width, height, depth, static_cast<u32>(mipmaps), gcm_format, diagnostic_poison_word);
						}
						// EXCISE-END texture-reuse-poison

						clear_texture(cmd, image, gcm_format, 0, mipmaps, clear_word);
					}
				}
			}

			if (!image)
			{
				// TODO(excise): level 2; a fresh host allocation.
				MTL_PROBE_LATCH(2, "texture/create");
				ensure(!cached.exists());
				image = create_image(cmd, get_texture_format(gcm_format, m_supports_bc), get_texture_type(type), width, height, depth, static_cast<u8>(mipmaps));

				if (!image)
				{
					// The allocation still failed after the retry.  Report it
					// to the shared cache instead of crashing at the first use.
					return nullptr;
				}

				// TODO(excise): level 5; MTL_PROBE_VARIANT=poison, the fresh allocation.
				if (diagnostic_poison)
				{
					clear_texture(cmd, image, gcm_format, 0, mipmaps, diagnostic_poison_word);
					MTL_NOTE(2, "Metal 4: poison texture, address 0x%x, %ux%ux%u, %u mips, fmt 0x%x, word 0x%08x",
						rsx_range.start, width, height, depth, static_cast<u32>(mipmaps), gcm_format, diagnostic_poison_word);
				}
				image->set_format_class(rsx::classify_format(gcm_format));

				cached.reset(rsx_range);
				cached.set_image_type(type);
				cached.set_gcm_format(gcm_format);
				cached.create(width, height, depth, mipmaps, image, pitch, true);
			}

			cached.set_view_flags(swizzle_flags);
			cached.set_context(context);
			cached.set_swizzled(swizzled);
			cached.set_dirty(false);

			image->set_native_component_layout(get_component_mapping(gcm_format, swizzle_flags));

			if (context != rsx::texture_upload_context::blit_engine_dst)
			{
				AUDIT(cached.get_memory_read_flags() != rsx::memory_read_flags::flush_always);
				read_only_range = cached.get_min_max(read_only_range, rsx::section_bounds::locked_range);
				cached.protect(utils::protection::ro);
			}
			else
			{
				// The blit engine writes guest big-endian words, so a flush of
				// this section exchanges them exactly as a framebuffer section does
				// Protection is handled by the caller.
				cached.set_unpack_swap_bytes(true);
				no_access_range = cached.get_min_max(no_access_range, rsx::section_bounds::locked_range);
			}

			update_cache_tag();
			return &cached;
		}

		cached_texture_section* create_nul_section(command_recorder& /*cmd*/, const utils::address_range32& rsx_range, const rsx::image_section_attributes_t& attrs,
			const rsx::GCM_tile_reference& /*tile*/, bool /*memory_load*/) override
		{
			auto& cached = *find_cached_texture(rsx_range, { .gcm_format = RSX_GCM_FORMAT_IGNORED }, true, false, false);
			ensure(!cached.is_locked());

			cached.reset(rsx_range);
			cached.create_dma_only(attrs.width, attrs.height, attrs.pitch);
			cached.set_dirty(false);
			// A DMA-only section is guest big-endian too; its writeback must
			// exchange the word.
			cached.set_unpack_swap_bytes(true);

			no_access_range = cached.get_min_max(no_access_range, rsx::section_bounds::locked_range);
			update_cache_tag();
			return &cached;
		}

		cached_texture_section* upload_image_from_cpu(command_recorder& cmd, const utils::address_range32& rsx_range, u16 width, u16 height, u16 depth, u16 mipmaps, u32 pitch, u32 gcm_format,
			rsx::texture_upload_context context, const std::vector<rsx::subresource_layout>& subresource_layout, rsx::texture_dimension_extended type, bool input_swizzled) override
		{
			// EXCISE-BEGIN texture-upload-poison-state
			// TODO(excise): level 5; MTL_PROBE_VARIANT=poison, the uploaded allocation.
			const bool diagnostic_poison = probe::variant("poison");
			const u32 diagnostic_poison_word = diagnostic_poison ? probe::poison_word(rsx_range.start) : 0;
			// EXCISE-END texture-upload-poison-state

			auto* section = create_new_texture(cmd, rsx_range, width, height, depth, mipmaps, pitch, gcm_format, context, type, input_swizzled,
				rsx::component_order::default_, 0);

			if (!section)
			{
				// The shared cache returns an empty result when the upload
				// could not allocate, instead of dereferencing a nil section.
				return nullptr;
			}

			// The subresource coverage of the upload against the chain the section
			// declares.  A chain that stops early leaves every minified fetch
			// reading the tail of the allocation, which is black on a freshly
			// created private texture.
			// The shared layout walks mip levels only for a 3D texture: the
			// depth of a 3D image is part of each mip's subresource, not a layer
			// index.  Multiplying by depth counted slices that were never supplied,
			// so every 3D upload looked partial and took the clear path.
			const u32 layer_count =
				(type == rsx::texture_dimension_extended::texture_dimension_cubemap) ? 6u : 1u;
			const u32 expected = static_cast<u32>(mipmaps) * layer_count;
			const u32 supplied = static_cast<u32>(subresource_layout.size());

			MTL_PROBE_HISTOGRAM(2, "texture upload declared mips", static_cast<u32>(mipmaps), "declared mip count");
			MTL_PROBE_HISTOGRAM(2, "texture upload subresources", supplied, "uploaded subresource count");
			MTL_PROBE_HISTOGRAM(2, "texture upload format", gcm_format, "gcm upload format");

			// EXCISE-BEGIN upload-partial-latch
			if (supplied < expected)
			{
				MTL_PROBE_LATCH(2, "texture/upload partial");
			}
			// EXCISE-END upload-partial-latch

			// An upload that does not cover every level leaves the rest of the
			// image with whatever the previous occupant of the address left in it,
			// and a Metal image that was never rendered into is not even zeroed.
			// The image is cleared first and the upload then writes the levels it
			// covers.
			if (supplied < expected)
			{
				// TODO(excise): level 2; an upload that leaves a level unwritten.
				MTL_PROBE_LATCH(2, "texture/upload cleared levels");
				u32 clear_word = 0;

				// EXCISE-BEGIN texture-upload-poison
				clear_word = diagnostic_poison ? diagnostic_poison_word : 0;

				if (diagnostic_poison)
				{
					MTL_NOTE(2, "Metal 4: poison upload cleared levels, address 0x%x, %ux%ux%u, %u mips, fmt 0x%x, word 0x%08x",
						rsx_range.start, width, height, depth, static_cast<u32>(mipmaps), gcm_format, diagnostic_poison_word);
				}
				// EXCISE-END texture-upload-poison

				// Only the levels this upload does not write are cleared.  The
				// supplied levels are overwritten by the upload immediately after, so
				// clearing the whole chain doubled the bytes of every partial upload.
				// The levels are walked in runs, so a hole costs one clear.
				u32 supplied_levels = 0;

				for (const rsx::subresource_layout& subresource : subresource_layout)
				{
					if (subresource.level < 32)
					{
						supplied_levels |= 1u << subresource.level;
					}
				}

				if (mipmaps > 32)
				{
					// A chain this long has no bitmask; clear all of it as before.
					clear_texture(cmd, section->get_raw_texture(), gcm_format, 0, mipmaps, clear_word);
				}
				else
				{
					for (u32 level = 0; level < mipmaps;)
					{
						if (supplied_levels & (1u << level))
						{
							++level;
							continue;
						}

						u32 run_end = level;

						while (run_end < mipmaps && !(supplied_levels & (1u << run_end)))
						{
							++run_end;
						}

						clear_texture(cmd, section->get_raw_texture(), gcm_format,
							static_cast<u8>(level), static_cast<u8>(run_end - level), clear_word);

						level = run_end;
					}
				}
			}

			upload_texture_data(cmd, section->get_raw_texture(), gcm_format, input_swizzled, subresource_layout);
			section->last_write_tag = rsx::get_shared_tag();
			return section;
		}

		void set_component_order(cached_texture_section& section, u32 gcm_format, rsx::component_order flags) override
		{
			if (flags == section.get_view_flags())
			{
				return;
			}

			auto* image = section.get_raw_texture();
			ensure(image);
			image->set_native_component_layout(get_component_mapping(gcm_format, flags));
			section.set_view_flags(flags);
		}

	public:
		// TODO(excise): level 2; the texture barrier count, reported at the first draw.
		u32 diagnostic_texture_barriers = 0;

		// A cyclic reference queues one barrier request for the renderer.  The surface
		// is both a render target and a sampled input, and only a pass boundary orders
		// that pair on Metal.
		bool consume_texture_barrier_request()
		{
			const bool requested = m_texture_barrier_requested;
			m_texture_barrier_requested = false;
			return requested;
		}

	protected:
		void insert_texture_barrier(command_recorder&, texture*, bool) override
		{
			// TODO(excise): level 2; count the request.
			++diagnostic_texture_barriers;
			m_texture_barrier_requested = true;
		}

		bool render_target_format_is_compatible(texture* tex, u32 gcm_format) override
		{
			if (tex->pixel_format() == get_texture_format(gcm_format, m_supports_bc))
			{
				return true;
			}

			// Any depth surface can serve any depth request.  The shader samples the
			// plane as a depth value, so the surface's own precision is what the guest
			// gets; the request only names the pack it would have been uploaded from.
			// Vulkan accepts the same depth set.  Its
			// colour/depth pairs cannot be mirrored: Metal cannot view a depth texture
			// as a colour one, and the sampler's channel swizzle is per-format.
			return is_depth_format(tex->pixel_format()) && rsx::helpers::is_gcm_depth_format(gcm_format);
		}

		void prepare_for_dma_transfers(command_recorder&) override
		{}

		void cleanup_after_dma_transfers(command_recorder&) override
		{}

	public:
		using baseclass::texture_cache;

		void destroy() override
		{
			clear();

			// The in-place staging images outlive a transfer, so the cache
			// returns them with the rest of its state.  The manager is still alive
			// here (its own shutdown follows), and the timeline covers any command
			// buffer that still names one.
			m_blitter.shutdown();
		}

		bool is_depth_texture(u32 rsx_address, u32 rsx_size) override
		{
			reader_lock lock(m_cache_mutex);

			auto& block = m_storage.block_for(rsx_address);

			if (block.get_locked_count() == 0)
			{
				return false;
			}

			for (auto& tex : block)
			{
				if (tex.is_dirty())
				{
					continue;
				}

				if (!tex.overlaps(rsx_address, rsx::section_bounds::full_range))
				{
					continue;
				}

				if ((rsx_address + rsx_size - tex.get_section_base()) <= tex.get_section_size())
				{
					return tex.is_depth_texture();
				}
			}

			return false;
		}

		bool on_frame_end() override
		{
			const u64 before = m_storage.memory_in_use();

			trim_sections();

			if (m_storage.m_unreleased_texture_objects >= m_max_zombie_objects)
			{
				purge_unreleased_sections();
			}

			baseclass::on_frame_end();

			// Release the temporary subresource cache first.  Its views point at
			// this pool, so trimming before the base releases them destroys images the
			// shared cache still hands out.  Only unreferenced entries leave, so a
			// temporary the current frame still samples survives the trim.
			// The pool is bounded by bytes as well as count.  A 256-entry pool of
			// full-resolution temporaries is hundreds of MB on an 8 GB machine, and
			// the count alone never noticed.
			const auto temporary_bytes = [this]
			{
				u64 bytes = 0;

				for (const auto& entry : m_temporary_surfaces)
				{
					if (entry)
					{
						bytes += entry->bytes;
					}
				}

				return bytes;
			};

			u64 cached_bytes = temporary_bytes();
			const u64 before_cached_bytes = cached_bytes;

			if (m_temporary_surfaces.size() > max_cached_image_pool_size || cached_bytes > m_max_cached_image_bytes)
			{
				for (auto it = m_temporary_surfaces.begin();
					(m_temporary_surfaces.size() > max_cached_image_pool_size / 2 || cached_bytes > m_max_cached_image_bytes / 2) &&
					it != m_temporary_surfaces.end();)
				{
					if (!(*it)->has_refs())
					{
						temporary_texture* entry = it->get();
						const auto range = m_temporary_index.equal_range(entry->properties_encoding);

						for (auto index = range.first; index != range.second; ++index)
						{
							if (index->second == entry)
							{
								m_temporary_index.erase(index);
								break;
							}
						}

						cached_bytes -= entry->bytes;

						it = m_temporary_surfaces.erase(it);
					}
					else
					{
						++it;
					}
				}
			}

			return m_storage.memory_in_use() != before || cached_bytes != before_cached_bytes;
		}

		// Resolve one RSX texture unit to the Metal image of this draw.  `descriptor`
		// is the unit's latch.  A legal descriptor can carry a
		// deferred operation and no image yet; this call materializes it before the
		// render pass opens, as VK and GL do.  `deferred`
		// reports that the returned image was produced here, so the caller records
		// the transfer write for the scheduler.
		//
		// The host view - the sRGB format a gamma texture is fetched through - is
		// chosen here and written back into the descriptor's format, so the caller
		// captures its sampler after this call and sees the format it will really
		// sample.  A null return means the unit resolved to no image.
		texture* resolve_texture_image(command_recorder& cmd, rsx::sampled_image_descriptor_base* descriptor,
			bool& deferred);

		// Package a resolved image with its sampler for the unit's argument entry.
		// A null image or sampler yields an empty bind, the "unit not bound" value
		// the argument tables already use.
		static texture_bind make_texture_bind(const texture* image, MTL::SamplerState* sampler);

		// Run one guest 2D-engine transfer on the GPU through the shared
		// upload_scaled_image.  False means the
		// shared code declined before touching the cache, so the caller runs its CPU
		// fallback with the cache in its original state.
		template <typename surface_store_type>
		bool blit(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, bool interpolate,
			surface_store_type& rtts, command_recorder& cmd)
		{
			rsx::blit_op_result reply = upload_scaled_image(src, dst, interpolate, cmd, rtts, m_blitter);

			if (!reply.succeeded)
			{
				return false;
			}

			if (reply.dst_range.valid())
			{
				flush_if_cache_miss_likely(cmd, reply.dst_range);
			}

			return true;
		}
	};
}

#endif // RSX_ENABLE_METAL4
