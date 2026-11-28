// R8: the capture readback helpers, split out of MTLGSRender.cpp.  The definition
// lives in MTLFrameCapture.cpp; the counters the capture shares with the draw and
// present paths stay in MTLDiagnosticState.h, so this header only names the work.
#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLCommandRecorder.h"
#include "MTLResourceManager.h"

namespace mtl
{
	// Copy one host image into a shared buffer, hash it and write it to the probe
	// dump directory as a `.bin` of the image's own texel layout.  A compressed
	// image is sized in blocks; every other format is sized in pixels, and the row
	// pitch is padded so the copy is aligned and the hash covers the row bytes
	// only.  The call commits the frame early and waits for the copy, because the
	// readback has to be observable on the CPU.
	//
	// The dump is a diagnostic: with `probe::at_least(5)` off, or the image
	// outside the supported formats and extents, or the byte budget spent, the
	// call returns without touching the GPU.
	void dump_host_image(command_recorder& recorder, resource_manager& resources, MTL::Texture* image,
		const char* label, u32 serial, u32 address);
}

#endif // RSX_ENABLE_METAL4
