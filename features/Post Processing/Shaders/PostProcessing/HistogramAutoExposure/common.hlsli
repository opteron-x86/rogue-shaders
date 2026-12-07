#ifndef POSTPROCESSING_HISTOGRAM_AUTO_EXPOSURE_COMMON_HLSLI
#define POSTPROCESSING_HISTOGRAM_AUTO_EXPOSURE_COMMON_HLSLI

// Mirrors HistogramAutoExposure::AutoExposureCB in src/Features/PostProcessing/HistogramAutoExposure.h.
cbuffer AutoExposureCB : register(b1)
{
	float2 AdaptArea;
	float2 AdaptationRange;
	float AdaptLerp;
	float ExposureCompensation;
	float PurkinjeStartEV;
	float PurkinjeMaxEV;
	float PurkinjeStrength;
	float ExposureTarget;
	float PurkinjeLocalWeight;
	float ScotopicDesaturation;
	float ScotopicGrainStrength;
	uint AutoExposureFrameCount;

	float2 pad;
};

#endif
