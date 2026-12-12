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
	float SkyWeight;
	float SunExclusionStrength;
	float2 SunNDC;
	float2 InvProjScale;
	float SunInnerCos;
	float SunOuterCos;
	uint MeterWidth;
	uint MeterHeight;
	uint MeteringFlags;
	float DarkAdaptLerp;
	float HighlightSuppression;
	float HighlightStartEV;
};

#endif
