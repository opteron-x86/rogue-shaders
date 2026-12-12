#pragma once

struct LightLimitFix;

/// Per-reference native light editing. Store IDs only, never keep a pointer from a previous scan.
namespace NativeEmitterEditor
{
	void Draw(LightLimitFix& lights);
}
