#include "AreaAverage.hlsli"
#include "FoveatedRendering.hlsli"
#include "Srgb.hlsli"

Texture2D<float4> compositionTexture;

float CompressAxis(float eyeUV, float centerSizeAxis, float centerShiftAxis, float edgeRatioAxis) {
	float c0 = (1. - centerSizeAxis) / 2.;
	float c1 = (edgeRatioAxis - 1.) * c0 * (centerShiftAxis + 1.) / edgeRatioAxis;
	float c2 = (edgeRatioAxis - 1.) * centerSizeAxis + 1.;

	float loBound = c0 * (centerShiftAxis + 1.) / c2;
	float hiBound = c0 * (centerShiftAxis - 1.) / c2 + 1.;
	float center = eyeUV * c2 / edgeRatioAxis + c1;

	if (eyeUV < loBound) {
		float d2 = eyeUV * c2;
		float g1 = eyeUV / max(loBound, 1e-6);
		return g1 * center + (1. - g1) * d2;
	}

	if (eyeUV > hiBound) {
		float d3 = (eyeUV - 1.) * c2 + 1.;
		float g2 = (1. - eyeUV) / max(1. - hiBound, 1e-6);
		return g2 * center + (1. - g2) * d3;
	}

	return center;
}

float2 SourceEdge(float2 edge, float2 shift) {
	float2 uv = saturate(edge / (optimizedResolution * eyeSizeRatio));
	return targetResolution * float2(
		CompressAxis(uv.x, centerSize.x, shift.x, edgeRatio.x),
		CompressAxis(uv.y, centerSize.y, shift.y, edgeRatio.y)
	);
}

float4 main(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target {
	uint2 pixel = uint2(position.xy);
	bool right = pixel.x >= optimizedResolution.x;
	if (right) {
		pixel.x = 2 * optimizedResolution.x - 1 - pixel.x;
	}
	float2 shift = right ? centerShiftRight : centerShiftLeft;
	float2 lo = SourceEdge(pixel, shift);
	float2 hi = SourceEdge(pixel + 1, shift);

	// Padding collapses to the outer edge. Keep a full texel inside this eye.
	float2 extra = 0.5 * max(1.0 - (hi - lo), 0.0);
	lo = clamp(lo - extra, 0, targetResolution - 1);
	hi = clamp(hi + extra, 1, targetResolution);
	float4 color = AreaAverage(compositionTexture, lo, hi, targetResolution, right);
	if (encodeSrgb) {
		color.rgb = EncodeSrgb(color.rgb);
	}
	return color;
}
