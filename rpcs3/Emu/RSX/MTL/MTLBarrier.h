#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	// The stages the backend can actually have written.  A queue-scope
	// producer of a resource does not need the full StageAll: it needs every
	// stage that could have run a draw, copy or dispatch.  Naming those lets the
	// driver overlap an unrelated stage class, while `StageAll` as a *consumer*
	// stays the safe backstop for an unknown successor.
	constexpr MTL::Stages all_write_stages =
		MTL::StageVertex | MTL::StageFragment | MTL::StageTile | MTL::StageBlit | MTL::StageDispatch;

	// One hazard edge: the stages that must complete, the stages that must observe
	// the completion, and the scope of the observation.  The default
	// scope is the device, because a weaker one under-orders an ordinary edge
	// `.resourceAlias` is only for simultaneously aliased
	// addresses, and flushes to system memory, so it is never ordinary.
	struct barrier_spec
	{
		MTL::Stages producer = 0;
		MTL::Stages consumer = 0;
		MTL4::VisibilityOptions visibility = MTL4::VisibilityOptionDevice;

		// The producer already ran in a closed encoder, so the queue-scope form
		// orders it.  A producer in the open encoder uses the cheaper
		// encoder-scope form, when its stages allow it.
		bool cross_pass = false;
	};

	// A render encoder cannot order work that follows its own fragment or tile
	// stages: the tile is already flushed when the barrier runs.  Such an edge needs
	// a pass split.
	bool stages_legal_intra_pass(MTL::Stages producer);

	// The producers to carry past an encoder close.  The next pass may be empty,
	// and Metal drops a barrier aimed at a pass with no work for the consumer
	// stage, so a render successor's close must re-emit the writes it follows.
	//
	// The test is per stage, not per encoder.  An inherited producer is ordered
	// only when the closing encoder actually ran that same stage: a blit encoder
	// orders nothing a draw wrote, and a vertex-only pass orders nothing the
	// fragment stage wrote, so those producers still have to travel.  A
	//  -render successor is covered by the StageAll backstop at this close, so
	// nothing carries.
	inline MTL::Stages carried_producers_after_close(MTL::Stages encoder_writes, MTL::Stages carried_in,
		MTL::Stages encoder_used, bool next_is_render_pass)
	{
		if (!next_is_render_pass)
		{
			return 0;
		}

		return encoder_writes | (carried_in & ~encoder_used);
	}

	// The single barrier chokepoint.  Every barrier in the backend is
	// emitted here, so the hazard decisions stay recordable.  A false result is a
	// pass-split request: the scheduler owns the producer/consumer pair that replaces
	// it, because it owns the pass nodes.
	bool emit_barrier(MTL4::CommandEncoder* encoder, const barrier_spec& spec);

	// The queue-scope form.  It orders work that already ran in an
	// earlier encoder before the consumer stages of the open encoder.  The presenter
	// uses it to order the frame's render work before its own copy.
	void emit_queue_barrier(MTL4::CommandEncoder* encoder, const barrier_spec& spec);

	// The producer-side queue-scope form.  It orders the open
	// encoder's own work before the stages of later encoders.  A render-pass resolve
	// needs this form: the consumer form leaves a window in which the resolved image
	// is not yet visible.
	void emit_producer_barrier(MTL4::CommandEncoder* encoder, const barrier_spec& spec);
}

#endif // RSX_ENABLE_METAL4
