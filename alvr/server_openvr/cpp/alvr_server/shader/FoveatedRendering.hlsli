cbuffer FoveationVars {
	uint2 targetResolution;
	uint2 optimizedResolution;
	float2 eyeSizeRatio;
	float2 centerSize;
	float2 centerShiftLeft;
	float2 centerShiftRight;
	float2 edgeRatio;
	uint encodeSrgb;
	float padding;
};
