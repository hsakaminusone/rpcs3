#pragma once

// The guard below is defined by MTLAvailability.h, not by the compiler command
// line, so the header must include it: a translation unit that includes this
// header alone would otherwise compile the graph away.
#include "MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include "util/types.hpp"

#include <array>
#include <cstdint>

namespace mtl
{
	// A-5: the pass graph of one segment between readbacks.
	//
	// The backend records while it encodes, so it cannot reorder the whole
	// segment the way an offline render graph can.  What it can do is make the
	// one decision that is still open when a pass closes: what each attachment
	// stores.  Metal 4 exposes setColorStoreAction/setDepthStoreAction/
	// setStencilStoreAction on the open encoder, so the store is chosen at the
	// close, after the next pass's descriptor is known, not when the pass opens.
	//
	// The graph therefore records the pass that is open and answers one question
	// at every boundary: does the pass about to open overwrite the image this
	// pass would store?  It does when the next pass attaches the same image and
	// subresource with LoadActionClear or LoadActionDontCare: the next pass does
	// not read the old content, so storing it is pure tile traffic.  Everything
	// the graph cannot prove stores, because correctness never depends on an
	// elision.  An attachment whose descriptor carries a resolve always stores:
	// the resolve is part of the same store action.
	//
	// The record is also the segment's accounting (passes, copies, bytes).  It is
	// reset at every readback and at every frame boundary, because a readback
	// materialises the attachment and a frame boundary retires every resource.
	class pass_graph
	{
	public:
		static constexpr u32 color_capacity = 4;

		// The C1 batch key: a draw may join the render encoder that is already
		// open only when all four conditions hold.  Each is a different way the
		// open pass stopped being the pass this draw would build:
		//
		//   encoder_open          the instrumented path may have ended the encoder
		//                         after the previous draw.
		//   recorder_owns_encoder a copy, upload, readback, resolve or slot
		//                         re-entry closed it behind the cached pointer.
		//   pass_key_matches      the attachment set, resolve targets, visibility
		//                         buffer, sample count and extent are unchanged.
		//   samples_attachment    no sampled vertex or fragment texture overlaps
		//                         an attachment of the open pass (Metal has no
		//                         feedback primitive).
		//
		// The graph owns the predicate so the A-5 batch decision has one home;
		// correctness still comes from the recorder, and a false positive is
		// rejected by the caller's encoder and pass-key checks.
		struct batch_key
		{
			bool encoder_open = false;
			bool recorder_owns_encoder = false;
			bool pass_key_matches = false;
			bool samples_attachment = false;

			bool absorbs() const
			{
				return encoder_open && recorder_owns_encoder && pass_key_matches && !samples_attachment;
			}
		};

		// The identity of an attached image.  A pass may attach the same texture
		// at a different level or slice, and the store must not be elided across
		// them (they are different subresources).  The extent is part of the key:
		// a later clear covers only that pass's render area, so a pass that stored
		// a larger area must not be elided against a smaller one.
		struct attachment_key
		{
			u64 image = 0;
			u32 level = 0;
			u32 slice = 0;
			u32 depth_plane = 0;
			u32 width = 0;
			u32 height = 0;

			bool operator==(const attachment_key& other) const
			{
				return image == other.image && level == other.level && slice == other.slice &&
					depth_plane == other.depth_plane && width == other.width && height == other.height;
			}
		};

		// One attachment as the pass uses it.  `loads` is false for Clear and
		// DontCare: the pass replaces the content and does not need the old tile.
		// `stores` is false when the descriptor already asks for DontCare, so the
		// pass writes no tile traffic and there is nothing to elide.  `resolves`
		// marks a store action that also carries a multisample resolve.
		struct attachment_use
		{
			attachment_key key{};
			// The descriptor's real attachment index.  `pass_use` stores the used
			// attachments compactly, so the store plan's position is not the
			// Metal attachment index (B-4).
			u32 index = 0;
			bool loads = true;
			bool stores = true;
			bool resolves = false;
			// REVIEW VI §7.5: the image lives only in this pass's tile (a
			// memoryless texture).  It has no contents to load and no memory to
			// store, so the compiled plan always resolves its action to DontCare
			// and it can never overwrite a persistent image for an elision.
			bool transient = false;
			u64 bytes = 0;
		};

		// One pass's attachment set.  The depth and stencil halves of a combined
		// image are separate uses (they store independently) but carry the same
		// key.
		struct pass_use
		{
			std::array<attachment_use, color_capacity> color{};
			u32 color_count = 0;
			attachment_use depth{};
			bool has_depth = false;
			attachment_use stencil{};
			bool has_stencil = false;
		};

		// The store decisions for a pass that is closing.  A true entry keeps the
		// descriptor's store action (which may be a resolve); a false entry is a
		// demonstrated overwrite and is set to DontCare by the caller.
		struct store_plan
		{
			std::array<bool, color_capacity> color_store{ true, true, true, true };
			bool depth_store = true;
			bool stencil_store = true;
			u64 elided_bytes = 0;
		};

		// A readback materialises every attachment, so the elisions do not carry
		// across it.  A frame boundary retires every resource for the same reason.
		void begin_segment();
		void end_segment() { begin_segment(); }

		// Record a pass that has just opened.  The graph keeps it until the pass
		// closes; a pass that never closes (device loss) is dropped by the next
		// begin_segment().
		void begin_pass(const pass_use& pass);

		// The pass closed.  Its accounting is already in the segment totals.
		void end_pass() { m_open = {}; m_open_valid = false; }

		// True while a recorded pass is open.  close_encoder() asks this before it
		// applies a plan, so an internal pass never touches the graph.
		bool pass_open() const { return m_open_valid; }

		// The pass that is open, for the store actions its encoder still needs.
		const pass_use& open_pass_use() const { return m_open; }

		// A compute or blit command the segment encoded.  `bytes` is the larger of
		// the copy's two sides, so the segment total is a lower bound on traffic.
		void note_copy(u64 bytes);

		// The store plan for the open pass when `next` opens.  A null `next` (a
		// copy, resolve, readback or frame end) stores everything.
		store_plan plan_boundary(const pass_use* next);

		// True when the open pass holds an attachment over `key`.  The texture
		// cache asks this before it copies a feedback read: an attachment of the
		// open pass is the H1 case Metal has no feedback primitive for.
		bool attached(const attachment_key& key) const;

		// Segment counters, read by the diagnostics overlay.
		u32 passes() const { return m_passes; }
		u32 copies() const { return m_copies; }
		u64 load_bytes() const { return m_load_bytes; }
		u64 store_bytes() const { return m_store_bytes; }
		u64 elided_store_bytes() const { return m_elided_bytes; }
		u32 elisions() const { return m_elisions; }
		u64 copy_bytes() const { return m_copy_bytes; }

		// The byte size of one texel of a Metal format, or 0 when the format is
		// not one the backend attaches.  Attachment traffic is reported, never
		// gated, on this value: an unknown format just counts zero.
		static u32 texel_size(u64 pixel_format);

	private:
		bool attach_overwritten(const pass_use& next, const attachment_key& key) const;
		void account_pass(const pass_use& pass);

		pass_use m_open{};
		bool m_open_valid = false;
		u32 m_passes = 0;
		u32 m_copies = 0;
		u64 m_load_bytes = 0;
		u64 m_store_bytes = 0;
		u64 m_elided_bytes = 0;
		u32 m_elisions = 0;
		u64 m_copy_bytes = 0;
	};
}

#endif // RSX_ENABLE_METAL4
