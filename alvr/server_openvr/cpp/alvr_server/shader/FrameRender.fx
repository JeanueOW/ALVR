#include "AreaAverage.hlsli"

cbuffer FrameRenderParams {
	float encodingGamma;
	float _padding0;
	float _padding1;
	float _padding2;
	float4 texBounds[2]; // (uMin, vMin, uMax, vMax) sorted min<=max per eye
};

Texture2D txLeft : register(t0);
Texture2D txRight : register(t1);
SamplerState samLinear : register(s0);

struct VS_INPUT
{
	float4 Pos : POSITION;
	float2 Tex : TEXCOORD;
	uint    View : VIEW;
};

struct PS_INPUT
{
	float4 Pos : SV_POSITION;
	float2 Tex : TEXCOORD;
	uint    View : VIEW;
};

#define SRGB_GAMMA_TO_NONLINEAR (1.0 / 2.4)
#define SRGB_GAMMA_TO_LINEAR (2.4)
static const float LANCZOS_PI = 3.14159265359;

float4 EncodingLinearToNonlinearRGB(float4 color, float gamma)
{
	float4 nonlinearColor;

	nonlinearColor.r = (color.r <= 0.0) ? color.r : pow(abs(color.r), gamma);
	nonlinearColor.g = (color.g <= 0.0) ? color.g : pow(abs(color.g), gamma);
	nonlinearColor.b = (color.b <= 0.0) ? color.b : pow(abs(color.b), gamma);
	nonlinearColor.a = (color.a <= 0.0) ? color.a : pow(abs(color.a), gamma);

	return nonlinearColor;
}

float4 LinearToNonlinearRGB(float4 color, float gamma)
{
	float4 nonlinearColor;

	nonlinearColor.r = (color.r <= 0.0031308) ? (color.r * 12.92) : (1.055 * pow(abs(color.r), gamma) - 0.055);
	nonlinearColor.g = (color.g <= 0.0031308) ? (color.g * 12.92) : (1.055 * pow(abs(color.g), gamma) - 0.055);
	nonlinearColor.b = (color.b <= 0.0031308) ? (color.b * 12.92) : (1.055 * pow(abs(color.b), gamma) - 0.055);
	nonlinearColor.a = (color.a <= 0.0031308) ? (color.a * 12.92) : (1.055 * pow(abs(color.a), gamma) - 0.055);

	return nonlinearColor;
}

float4 NonlinearToLinearRGB(float4 color, float gamma)
{
	float4 linearColor;

	linearColor.r = (color.r <= 0.04045) ? (color.r / 12.92) : pow(abs((color.r + 0.055) / 1.055), gamma);
	linearColor.g = (color.g <= 0.04045) ? (color.g / 12.92) : pow(abs((color.g + 0.055) / 1.055), gamma);
	linearColor.b = (color.b <= 0.04045) ? (color.b / 12.92) : pow(abs((color.b + 0.055) / 1.055), gamma);
	linearColor.a = (color.a <= 0.04045) ? (color.a / 12.92) : pow(abs((color.a + 0.055) / 1.055), gamma);

    return linearColor;
}

PS_INPUT VS(VS_INPUT input)
{
	PS_INPUT output = (PS_INPUT)0;
	output.Pos = input.Pos;
	output.Tex = input.Tex;
	output.View = input.View;

	return output;
}

float Lanczos2Weight(float x) {
	x = abs(x);
	if (x < 1e-4) {
		return 1.0;
	}
	if (x >= 2.0) {
		return 0.0;
	}
	float pix = LANCZOS_PI * x;
	float halfPix = 0.5 * pix;
	return (sin(pix) / pix) * (sin(halfPix) / halfPix);
}

float4 LoadClamped(Texture2D<float4> tex, int2 pos, int2 minTex, int2 maxTex, bool isOverlay) {
	float4 c = tex.Load(int3(clamp(pos, minTex, maxTex), 0));
	return isOverlay ? float4(c.rgb * c.a, c.a) : float4(c.rgb, 1.0);
}

float4 SampleLayer(Texture2D<float4> tex, float2 uv, float2 dx, float2 dy, float4 bounds, bool isOverlay) {
	uint2 size;
	tex.GetDimensions(size.x, size.y);
	int2 minTex = clamp(int2(floor(bounds.xy * size)), int2(0, 0), int2(size) - 1);
	int2 maxTex = clamp(int2(ceil(bounds.zw * size)) - 1, minTex, int2(size) - 1);

	float2 pixel = clamp(uv * size, float2(minTex) + 0.5, float2(maxTex) + 0.5);
	float2 span = max(abs(dx), abs(dy)) * size;
	float2 rel = pixel - 0.5;

	float4 result = float4(0.0, 0.0, 0.0, 1.0);

	// Exact 1:1 aligned hit: avoid any unnecessary resampling.
	[branch]
	if (all(abs(span - 1.0) < 0.01) && all(abs(rel - round(rel)) < 0.01)) {
		result = tex.Load(int3(clamp(int2(round(rel)), minTex, maxTex), 0));
	}
	// Upscaling, sub-pixel reprojection, and mild downscaling (<= 1.75x):
	// Separable anti-ringed Lanczos-2 preserves fine detail without CAS halos or contrast distortion.
	else if (all(span <= 1.75)) {
		float2 scale = max(span, 1.0);
		float2 invScale = 1.0 / scale;
		float2 radius = 2.0 * scale;

		int2 first = int2(ceil(rel - radius));
		int2 last = int2(floor(rel + radius));
		int countX = clamp(last.x - first.x + 1, 1, 8);
		int countY = clamp(last.y - first.y + 1, 1, 8);

		float wx[8];
		[loop]
		for (int ix = 0; ix < countX; ++ix) {
			wx[ix] = Lanczos2Weight(((first.x + ix) - rel.x) * invScale.x);
		}

		// Clamp strictly to the positive main-lobe neighborhood (2x2 for <=1x, scaled main lobe for
		// mild downscaling): eliminates all negative-lobe ringing halos while preserving real detail.
		float4 loBound = float4(1e20, 1e20, 1e20, 1e20);
		float4 hiBound = float4(-1e20, -1e20, -1e20, -1e20);
		float4 sum = 0.0;
		float weightSum = 0.0;
		[loop]
		for (int iy = 0; iy < countY; ++iy) {
			int sy = first.y + iy;
			float wy = Lanczos2Weight((sy - rel.y) * invScale.y);
			bool posY = wy > 0.0;
			float4 rowSum = 0.0;
			float rowWeight = 0.0;
			[loop]
			for (int ix = 0; ix < countX; ++ix) {
				float w = wx[ix];
				float4 sampleVal = LoadClamped(tex, int2(first.x + ix, sy), minTex, maxTex, isOverlay);
				if (posY && w > 0.0) {
					loBound = min(loBound, sampleVal);
					hiBound = max(hiBound, sampleVal);
				}
				rowSum += sampleVal * w;
				rowWeight += w;
			}
			sum += rowSum * wy;
			weightSum += rowWeight * wy;
		}

		float4 filtered = clamp(sum / max(weightSum, 1e-6), loBound, hiBound);
		if (isOverlay) {
			float a = saturate(filtered.a);
			result = float4(a > 1e-5 ? filtered.rgb / a : 0.0, a);
		} else {
			result = float4(filtered.rgb, 1.0);
		}
	} else {
		// Heavy downscaling (> 1.75x, e.g. Dual-Layer Outer): exact clamped area average.
		float2 halfSpan = 0.5 * clamp(span, 1.0, 8.0);
		float2 lo = SnapToTexel(pixel - halfSpan);
		float2 hi = SnapToTexel(pixel + halfSpan);
		int2 first = int2(floor(lo));
		int2 end = int2(ceil(hi));
		float4 sum = 0.0;
		[loop]
		for (int y = first.y; y < end.y; ++y) {
			float wy = min(hi.y, y + 1) - max(lo.y, y);
			[loop]
			for (int x = first.x; x < end.x; ++x) {
				float wx = min(hi.x, x + 1) - max(lo.x, x);
				sum += LoadClamped(tex, int2(x, y), minTex, maxTex, isOverlay) * (wx * wy);
			}
		}
		float2 area = max(hi - lo, 1e-6);
		sum /= area.x * area.y;
		if (isOverlay) {
			float a = saturate(sum.a);
			result = float4(a > 1e-5 ? sum.rgb / a : 0.0, a);
		} else {
			result = float4(sum.rgb, 1.0);
		}
	}

	return result;
}

float4 PS(PS_INPUT input) : SV_Target
{
	float4 color = float4(1.0, 0.0, 0.0, 1.0);
	uint eye = input.View & 1;
	uint correctionType = (input.View >> 1) & 0xF;
	uint shouldClamp = (input.View >> 5) & 1;
	bool isOverlay = ((input.View >> 6) & 1) != 0;

	float2 dx = ddx(input.Tex);
	float2 dy = ddy(input.Tex);
	if (eye == 1) {
		color = SampleLayer(txRight, input.Tex, dx, dy, texBounds[1], isOverlay);
	}
	else {
		color = SampleLayer(txLeft, input.Tex, dx, dy, texBounds[0], isOverlay);
	}

	if (shouldClamp == (uint)1) {
		color = clamp(color, 0.0, 1.0);
	}

	color = EncodingLinearToNonlinearRGB(color, encodingGamma);

	if (correctionType == (uint)1) { // sRGB manual encode
		color = LinearToNonlinearRGB(color, SRGB_GAMMA_TO_NONLINEAR);
	}
	else if (correctionType == (uint)2) { // non-HDR linear
		color = NonlinearToLinearRGB(color, SRGB_GAMMA_TO_LINEAR);
	}

	return color;
};