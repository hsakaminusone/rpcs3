#include "MTLSurfaceCache.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLStats.h"

namespace mtl
{
	namespace
	{
		void retag(surface* object, u32 address, u32 pitch)
		{
			object->rsx_pitch = pitch;
			object->queue_tag(address);
			object->last_use_tag = 0;
			object->stencil_init_flags = 0;
			object->memory_usage_flags = rsx::surface_usage_flags::unknown;
			object->raster_type = rsx::surface_raster_type::linear;
		}
	}

	surface_cache_traits::surface_storage_type surface_cache_traits::create_new_surface(command_list_type cmd, u32 address, rsx::surface_color_format format, u16 width, u16 height, u32 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling)
	{
		auto result = std::make_unique<surface>(cmd.resources(), cmd.get_blitter());
		result->create_color(address, format, width, height, pitch, antialias, scaling);
		result->add_ref();
		return result;
	}

	surface_cache_traits::surface_storage_type surface_cache_traits::create_new_surface(command_list_type cmd, u32 address, rsx::surface_depth_format2 format, u16 width, u16 height, u32 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling)
	{
		auto result = std::make_unique<surface>(cmd.resources(), cmd.get_blitter());
		result->create_depth(address, format, width, height, pitch, antialias, scaling);
		result->add_ref();
		return result;
	}

	bool surface_cache_traits::is_compatible_surface(const surface_type& surface, const surface_type& ref, u16 width, u16 height, u8 sample_count)
	{
		// The host pixel format fixes the storage, but the component layout fixes the
		// meaning of the sample: x8r8g8b8_z, x8r8g8b8_o and a8r8g8b8 share BGRA8Unorm
		// and differ only there.  A region merge keeps the destination surface's
		// format, so the source must present the same channels.
		return surface->pixel_format() == ref->pixel_format() &&
			surface->get_native_component_layout() == ref->get_native_component_layout() &&
			surface->get_spp() == sample_count &&
			surface->get_surface_width<rsx::surface_metrics::pixels>() == width &&
			surface->get_surface_height<rsx::surface_metrics::pixels>() == height;
	}

	bool surface_cache_traits::is_reusable_surface(const surface_type& surface, const surface_type& ref)
	{
		// The image shape must match, because the allocation is reused as it is
		// A surface the slot that invalidated it has not
		// finished with must not be handed to a new allocation: the command
		// buffer still renders into or samples this image even though the RSX
		// refcount is zero.
		return surface->value() && surface->pixel_format() == ref->pixel_format() &&
			surface->samples() == ref->samples() && surface->is_reusable_now();
	}

	bool surface_cache_traits::surface_is_pitch_compatible(const surface_storage_type& surface, u32 pitch)
	{
		return surface->get_rsx_pitch() == pitch;
	}

	bool surface_cache_traits::surface_matches_properties(const surface_storage_type& surface, rsx::surface_color_format format, u16 width, u16 height, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling, bool check_refs)
	{
		if (check_refs && surface->has_refs())
		{
			return false;
		}

		// The invalidated-resource reuse path asks with
		// check_refs set.  A refcount of zero is not enough: the Metal 4 command
		// buffer holds no strong reference, so the frame clock is the only proof
		// that the slot which invalidated this surface is done with the image.
		if (check_refs && !surface->is_reusable_now())
		{
			return false;
		}

		return surface->get_surface_color_format() == format &&
			surface->get_spp() == rsx::get_format_sample_count(antialias) &&
			surface->matches_dimensions(width, height) &&
			surface->get_resolution_scaling_config() == scaling;
	}

	bool surface_cache_traits::surface_matches_properties(const surface_storage_type& surface, rsx::surface_depth_format2 format, u16 width, u16 height, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling, bool check_refs)
	{
		if (check_refs && surface->has_refs())
		{
			return false;
		}

		if (check_refs && !surface->is_reusable_now())
		{
			return false;
		}

		return surface->get_surface_depth_format() == format &&
			surface->get_spp() == rsx::get_format_sample_count(antialias) &&
			surface->matches_dimensions(width, height) &&
			surface->get_resolution_scaling_config() == scaling;
	}

	void surface_cache_traits::invalidate_surface_contents(command_list_type, surface_type surface, rsx::surface_color_format format, u32 address, u32 pitch)
	{
		surface->set_format(format);

		// The channel meaning follows the new format, not the one the allocation
		// was created for.  A surface
		// retagged from one colour layout to another would otherwise sample with
		// the previous layout's swizzle.
		const std::array<MTL::TextureSwizzle, 4> layout = mtl::get_surface_component_layout(format);
		surface->set_native_component_layout(layout);

		if (surface->resolve_surface)
		{
			surface->resolve_surface->set_native_component_layout(layout);
		}

		retag(surface, address, pitch);
	}

	void surface_cache_traits::invalidate_surface_contents(command_list_type, surface_type surface, rsx::surface_depth_format2 format, u32 address, u32 pitch)
	{
		surface->set_format(format);
		retag(surface, address, pitch);
	}

	void surface_cache_traits::prepare_surface_for_drawing(command_list_type cmd, surface_type surface)
	{
		// A surface that is about to become an attachment must hold the guest
		// contents, because a partial write leaves the rest of the surface in place
		//
		surface->memory_barrier(cmd, rsx::surface_access::gpu_reference);
		surface->memory_usage_flags |= rsx::surface_usage_flags::attachment;
	}

	void surface_cache_traits::prepare_surface_for_sampling(command_list_type, surface_type)
	{
		// No Metal state tracks the binding: the pass scheduler owns attachment
		// selection.
	}

	void surface_cache_traits::notify_surface_invalidated(const surface_storage_type& surface)
	{
		// The frame tag is the reuse guard: the shared store may pick this surface
		// out of invalidated_resources for a new allocation as soon as its refcount
		// is zero, and only the slot's completion proves the command buffer that
		// used it is done.
		surface->stamp_invalidated();

		if (!surface->old_contents.empty())
		{
			// The deferred regions were never transferred, so drop their references.
			surface->clear_rw_barrier();
		}

		surface->release();
	}

	void surface_cache_traits::notify_surface_reused(const surface_storage_type& surface)
	{
		surface->state_flags |= rsx::surface_state_flags::erase_bkgnd;
		surface->add_ref();
	}

	void surface_cache_traits::notify_surface_persist(const surface_storage_type&)
	{
	}

	void surface_cache_traits::clone_surface(command_list_type cmd, surface_storage_type& sink, surface_type ref, u32 address, barrier_descriptor_t& prev, const rsx::surface_scaling_config_t& scaling)
	{
		const bool initialize = !sink || !sink->has_refs();

		if (!sink)
		{
			auto result = std::make_unique<surface>(cmd.resources(), cmd.get_blitter());

			// The clone keeps the reference format and sample count, and takes its
			// extent from the region.
			if (ref->is_depth_surface())
			{
				result->create_depth(address, ref->get_surface_depth_format(), prev.width, prev.height, ref->get_rsx_pitch(), ref->get_aa_mode(), scaling);
			}
			else
			{
				result->create_color(address, ref->get_surface_color_format(), prev.width, prev.height, ref->get_rsx_pitch(), ref->get_aa_mode(), scaling);
			}

			sink = std::move(result);
		}

		if (initialize)
		{
			sink->reset();
			sink->msaa_flags = rsx::surface_state_flags::ready;
			sink->add_ref();

			sink->set_aa_mode(ref->get_aa_mode());
			sink->format_info = ref->format_info;
			sink->memory_usage_flags = rsx::surface_usage_flags::storage;
			sink->state_flags = rsx::surface_state_flags::erase_bkgnd;
			sink->sample_layout = ref->sample_layout;
			sink->stencil_init_flags = ref->stencil_init_flags;
			sink->rsx_pitch = ref->get_rsx_pitch();
			sink->surface_width = prev.width;
			sink->surface_height = prev.height;
			sink->native_pitch = static_cast<u32>(prev.width) * ref->get_bpp() * ref->samples_x;

			// A reused sink was created for some earlier region, so its scaling and
			// channel layout are stale.  GL and VK copy both here
			// without it a
			// clone's dimensions and sampled channels come from the previous life.
			sink->set_resolution_scaling_config(scaling);
			sink->set_native_component_layout(ref->get_native_component_layout());

			if (sink->resolve_surface)
			{
				sink->resolve_surface->set_native_component_layout(ref->get_native_component_layout());
			}

			sink->queue_tag(address);
		}

		// A clone of a locked surface inherits the lock (,
		// ).  queue_tag() above clears texture_cache_metadata,
		// so this has to run after the initialisation block, or the clone stays
		// unlocked while the section it backs is still protected.
		sink->on_clone_from(ref);

		// EXCISE-BEGIN surface-diag
		ref->diag_note(rsx::surface_diag::event_kind::clone_from, static_cast<u32>(address));
		// EXCISE-END surface-diag

		if (!sink->old_contents.empty())
		{
			if (sink->get_surface_width<rsx::surface_metrics::pixels>() > prev.width ||
				sink->get_surface_height<rsx::surface_metrics::pixels>() > prev.height)
			{
				sink->write_barrier(cmd);
			}
			else
			{
				sink->clear_rw_barrier();
			}
		}

		prev.target = sink.get();
		sink->set_old_contents_region(prev, false);
	}

	surface_cache_traits::surface_storage_type surface_cache_traits::convert_pitch(command_list_type cmd, surface_storage_type& src, u32 out_pitch)
	{
		surface* ref = src.get();

		if (!ref || !ref->value() || ref->get_rsx_pitch() == out_pitch)
		{
			return {};
		}

		// The surface is a decoded image; the pitch is only the guest row
		// stride, so a change of pitch neither resizes nor reinterprets the
		// pixels.  The conversion is the old contents moved into an image created
		// at the new pitch, and the store inherits that image instead of
		// discarding the contents and reloading them from guest memory.
		//
		// A multisampled image cannot be the source of a blit, and its mosaic is
		// a separate allocation with its own layout.  Those keep the reload.
		if (ref->samples() > 1)
		{
			ref->state_flags = rsx::surface_state_flags::erase_bkgnd;
			return {};
		}

		auto result = std::make_unique<surface>(cmd.resources(), cmd.get_blitter());
		const u16 width = ref->get_surface_width<rsx::surface_metrics::pixels>();
		const u16 height = ref->get_surface_height<rsx::surface_metrics::pixels>();

		if (ref->is_depth_surface())
		{
			result->create_depth(ref->base_addr, ref->get_surface_depth_format(), width, height,
				static_cast<u16>(out_pitch), ref->get_aa_mode(), ref->resolution_scaling_config);
		}
		else
		{
			result->create_color(ref->base_addr, ref->get_surface_color_format(), width, height,
				static_cast<u16>(out_pitch), ref->get_aa_mode(), ref->resolution_scaling_config);
		}

		if (!result->value())
		{
			ref->state_flags = rsx::surface_state_flags::erase_bkgnd;
			return {};
		}

		result->add_ref();
		result->format_info = ref->format_info;
		result->stencil_init_flags = ref->stencil_init_flags;
		result->memory_usage_flags = ref->memory_usage_flags;
		result->sample_layout = ref->sample_layout;
		result->state_flags = rsx::surface_state_flags::ready;
		result->msaa_flags = rsx::surface_state_flags::ready;

		// The converted image stands in for the source's contents, so it also
		// inherits the guest tag, the raster layout and any texture-cache lock
		//
		result->on_clone_from(ref);

		// `on_clone_from` carries the source pitch, which is the one replaced.
		result->rsx_pitch = out_pitch;

		// The copy reads the source's stored depth or colour, so a pending
		// background load, a partial write and a resolve all have to reach the
		// image first.
		ref->memory_barrier(cmd, rsx::surface_access::transfer_read);

		// Same format, same rectangle: the typeless copy is one texture-to-texture
		// blit.
		const areai rect = { 0, 0,
			static_cast<s32>(std::min(ref->value()->width(), result->value()->width())),
			static_cast<s32>(std::min(ref->value()->height(), result->value()->height())) };

		const command_recorder::typeless_region source_region{ ref->value(), rect, 0, 0, 0, false };
		const command_recorder::typeless_region target_region{ result->value(), rect, 0, 0, 0, false };

		if (!cmd.copy_typeless(cmd, source_region, target_region))
		{
			// Handing the store a blank image would lose contents the guest cannot
			// reproduce; the reload is the safe answer.
			ref->state_flags = rsx::surface_state_flags::erase_bkgnd;
			return {};
		}

		// The copy wrote the converted image; a depth mirror made from it later
		// must not read as current against pre-copy contents.
		if (result->is_depth_surface())
		{
			result->note_depth_write();
		}

		// EXCISE-BEGIN surface-diag
		result->diag_note(rsx::surface_diag::event_kind::clone_from, static_cast<u32>(ref->base_addr));
		// EXCISE-END surface-diag

		return result;
	}

	bool surface_cache::trim(command_recorder& cmd, rsx::problem_severity severity)
	{
		// Present reads the snapshot, not this store's surfaces, so a busy
		// present queue does not block a trim.
		// Three completed frames of disuse: the slot guard alone would let a surface
		// go the instant its own commit finished, while a later, still-recording
		// frame can still reference it through a bind group the cache handed out.
		constexpr u64 trim_age = 3;
		// A depth mirror is a second full-size image kept only for sampling.
		// Two seconds of disuse at presentation rates is long enough that a
		// title cycling between areas is not paying an allocation and a copy
		// per return, and short enough that a surface the title stopped
		// sampling does not hold its mirror for the whole run.
		constexpr u64 mirror_idle_age = 120;
		const u64 current_frame = cmd.resources().frame_serial();
		u64 freed = 0;

		// Live depth surfaces keep their mirrors here, not in the
		// invalidated list below.  Release the mirrors idle past the limit;
		// the surface itself and its contents stay.
		for (auto it = m_depth_stencil_storage.begin_range(utils::address_range32::start_end(0, 0xFFFFFFFFu)); it != m_depth_stencil_storage.end(); ++it)
		{
			it->second->release_unused_mirror(current_frame, mirror_idle_age);
		}

		for (auto it = invalidated_resources.begin(); it != invalidated_resources.end();)
		{
			surface* const candidate = it->get();

			if (candidate->has_refs() || !candidate->is_reusable_now() ||
				current_frame < candidate->frame_tag + trim_age)
			{
				++it;
				continue;
			}

			it = invalidated_resources.erase(it);
			++freed;
		}

		if (freed)
		{
			stats::get().surfaces_freed.fetch_add(freed, std::memory_order_relaxed);
		}

		run_cleanup_internal(cmd, severity, 300, [](command_recorder&) {});

		return freed != 0;
	}
}

#endif // RSX_ENABLE_METAL4
