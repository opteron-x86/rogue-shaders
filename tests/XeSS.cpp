#include "Features/Upscaling/XeSSPolicy.h"

#include <cassert>
#include <cstdio>
#include <cstring>

int main()
{
	using namespace XeSSPolicy;

	// 1. Quality preset mapping (0=Native AA .. 4=Ultra Performance)
	assert(MapQualityMode(0) == QualitySetting::AA);
	assert(MapQualityMode(1) == QualitySetting::Quality);
	assert(MapQualityMode(2) == QualitySetting::Balanced);
	assert(MapQualityMode(3) == QualitySetting::Performance);
	assert(MapQualityMode(4) == QualitySetting::UltraPerformance);
	assert(MapQualityMode(99) == QualitySetting::Quality);

	// 2. Fallback resolution scaling matches XeSS 2.x/3.x official ratios
	const auto aa1440 = ComputeFallbackInputResolution(2560, 1440, 0);
	assert(aa1440.x == 2560 && aa1440.y == 1440);
	const auto q1440 = ComputeFallbackInputResolution(2560, 1440, 1);
	assert(q1440.x == 1506 && q1440.y == 847);
	const auto b1440 = ComputeFallbackInputResolution(2560, 1440, 2);
	assert(b1440.x == 1280 && b1440.y == 720);
	const auto p1440 = ComputeFallbackInputResolution(2560, 1440, 3);
	assert(p1440.x == 1113 && p1440.y == 626);
	const auto up1440 = ComputeFallbackInputResolution(2560, 1440, 4);
	assert(up1440.x == 853 && up1440.y == 480);
	const auto zeroRes = ComputeFallbackInputResolution(0, 1440, 1);
	assert(zeroRes.x == 0 && zeroRes.y == 0);

	// 3. Init flag builder (NDC velocity + auto-exposure + Reverse-Z / LDR / responsive mask)
	const uint32_t hdrRevZ = BuildInitFlags(true, false, true);
	assert((hdrRevZ & kInitFlagUseNDCVelocity) != 0);
	assert((hdrRevZ & kInitFlagEnableAutoExposure) != 0);
	assert((hdrRevZ & kInitFlagInvertedDepth) != 0);
	assert((hdrRevZ & kInitFlagResponsivePixelMask) != 0);
	assert((hdrRevZ & kInitFlagLDRInputColor) == 0);
	assert((hdrRevZ & kInitFlagHighResMV) == 0);

	const uint32_t ldrStdZ = BuildInitFlags(false, true, false);
	assert((ldrStdZ & kInitFlagInvertedDepth) == 0);
	assert((ldrStdZ & kInitFlagLDRInputColor) != 0);
	assert((ldrStdZ & kInitFlagResponsivePixelMask) == 0);

	// 4. Stored method sanitization preserves existing 0..3 indices and allows kXeSS (4)
	assert(SanitizeStoredMethod(kMethodNone, true) == kMethodNone);
	assert(SanitizeStoredMethod(kMethodTAA, true) == kMethodTAA);
	assert(SanitizeStoredMethod(kMethodFSR, true) == kMethodFSR);
	assert(SanitizeStoredMethod(kMethodDLSS, true) == kMethodDLSS);
	assert(SanitizeStoredMethod(kMethodXeSS, true) == kMethodXeSS);
	assert(SanitizeStoredMethod(kMethodCount, true) == kMethodFSR);

	assert(SanitizeStoredMethod(kMethodNone, false) == kMethodNone);
	assert(SanitizeStoredMethod(kMethodTAA, false) == kMethodTAA);
	assert(SanitizeStoredMethod(kMethodFSR, false) == kMethodFSR);
	assert(SanitizeStoredMethod(kMethodDLSS, false) == kMethodFSR);  // DLSS rejected when absent
	assert(SanitizeStoredMethod(kMethodXeSS, false) == kMethodXeSS); // XeSS preserved when DLSS hidden
	assert(SanitizeStoredMethod(99u, false) == kMethodFSR);

	// 5. Dropdown index round-trip with DLSS shown (5 items: 0..4)
	for (uint32_t m = 0; m < kMethodCount; ++m) {
		const int idx = MethodToComboIndex(m, true);
		assert(idx == static_cast<int>(m));
		assert(ComboIndexToMethod(idx, true) == m);
	}
	assert(ComboIndexToMethod(-1, true) == kMethodFSR);
	assert(ComboIndexToMethod(5, true) == kMethodFSR);

	// 6. Dropdown index round-trip with DLSS hidden (4 items: None=0, TAA=1, FSR=2, XeSS=3 -> enum 4)
	assert(MethodToComboIndex(kMethodNone, false) == 0);
	assert(MethodToComboIndex(kMethodTAA, false) == 1);
	assert(MethodToComboIndex(kMethodFSR, false) == 2);
	assert(MethodToComboIndex(kMethodXeSS, false) == 3);
	assert(MethodToComboIndex(kMethodDLSS, false) == 2);

	assert(ComboIndexToMethod(0, false) == kMethodNone);
	assert(ComboIndexToMethod(1, false) == kMethodTAA);
	assert(ComboIndexToMethod(2, false) == kMethodFSR);
	assert(ComboIndexToMethod(3, false) == kMethodXeSS);
	assert(ComboIndexToMethod(4, false) == kMethodFSR);

	// 7. Result string diagnostics
	assert(std::strcmp(ResultToString(Result::Success), "SUCCESS") == 0);
	assert(std::strcmp(ResultToString(Result::WarningOldDriver), "WARNING_OLD_DRIVER") == 0);
	assert(std::strcmp(ResultToString(Result::ErrorUnsupportedDevice), "ERROR_UNSUPPORTED_DEVICE") == 0);

	std::printf("XeSS ABI, preset scaling, and dropdown policy checks passed\n");
	return 0;
}
