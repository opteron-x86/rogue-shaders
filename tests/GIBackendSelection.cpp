// c++ -std=c++20 -O2 tests/GIBackendSelection.cpp -o build/test-gi && build/test-gi
#include "../src/GIBackendSelection.h"

#include <cassert>
#include <initializer_list>

int main()
{
	using GI::Backend;
	using GI::Selection;

	// Loaded legacy profiles retain the dispatcher's RT > RC > SS priority
	// until the user explicitly picks a single backend.
	Selection current{ true, true, true };
	assert(current.Preferred() == Backend::RayTraced);
	current.rayTraced = false;
	assert(current.Preferred() == Backend::RadianceCascades);
	for (auto backend : { Backend::Off, Backend::ScreenSpace, Backend::RadianceCascades, Backend::RayTraced, Backend::Off }) {
		current = Selection::Exclusive(backend);
		assert(current.Preferred() == backend);
		assert(current.screenSpace == (backend == Backend::ScreenSpace));
		assert(current.radianceCascades == (backend == Backend::RadianceCascades));
		assert(current.rayTraced == (backend == Backend::RayTraced));
		assert(current.RequestScreenSpace(false) == current.screenSpace);
		assert(current.RequestScreenSpace(true) == (current.screenSpace || current.radianceCascades));
	}

	const auto native = Selection::Exclusive(Backend::RadianceCascades);
	assert(native.RequestScreenSpace(true));
	assert(!native.screenSpace && native.Preferred() == Backend::RadianceCascades);

	assert(native.Resolve(true, true) == Backend::ScreenSpace);
	assert(native.Resolve(true, false) == Backend::Off);
	assert(native.Resolve(false, true) == Backend::RadianceCascades);
	assert(Selection::Exclusive(Backend::Off).Resolve(true, true) == Backend::Off);
	assert(Selection::Exclusive(Backend::RayTraced).Resolve(true, true) == Backend::RayTraced);

	struct BackendStub
	{
		bool active = false;
		mutable unsigned probes = 0;
		bool IsGIActive() const
		{
			++probes;
			return active;
		}
		struct
		{
			bool EnableNRCFallback = false;
		} settings;
	};
	BackendStub rt, rc;
	assert(!GI::HasNRCConsumer(rt, rc, false));
	rc.active = true;
	assert(!GI::HasNRCConsumer(rt, rc, false));
	assert(rc.probes == 0);
	rc.settings.EnableNRCFallback = true;
	assert(GI::HasNRCConsumer(rt, rc, false));
	rc.active = false;  // VR fallback, missing shaders, SSGI or Off
	assert(!GI::HasNRCConsumer(rt, rc, false));
	assert(GI::HasNRCConsumer(rt, rc, true));
	rc.settings.EnableNRCFallback = false;
	rt.active = true;
	assert(GI::HasNRCConsumer(rt, rc, false));
}
