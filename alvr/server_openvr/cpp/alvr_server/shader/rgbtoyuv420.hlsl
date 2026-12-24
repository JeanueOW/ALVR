#include "Srgb.hlsli"

cbuffer YUVParams {
	uint encodeSrgb;
	uint tenBit;
	uint hdr;
	uint padding;
};

Texture2D<float4> sourceTexture;

float3 ReadRgb(int2 pixel) {
	float3 rgb = sourceTexture.Load(int3(pixel, 0)).rgb;
	[branch]
	if (encodeSrgb) {
		rgb = EncodeSrgb(rgb);
	}
	return rgb;
}

// P010 stores the ten-bit code in the high bits of each UNORM16 component.
// Round explicitly because hardware UNORM conversion can undershoot the luma code
// assumed by chroma refinement by one step in 8-bit output.
float2 Pack(float2 value) {
	return tenBit ? floor(saturate(value) * 1023.0 + 0.5) * (64.0 / 65535.0)
	              : floor(saturate(value) * 255.0 + 0.5) / 255.0;
}

float Luma(float3 rgb) {
	return dot(rgb, hdr ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722));
}

float LumaPS(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target {
	return Pack(Luma(ReadRgb(int2(position.xy)))).x;
}

float2 ChromaPS(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target {
	int2 p = 2 * int2(position.xy);
	float3 rgb = (ReadRgb(p) + ReadRgb(p + int2(1, 0))
		+ ReadRgb(p + int2(0, 1)) + ReadRgb(p + int2(1, 1))) * 0.25;

	float2 chroma;
	if (hdr) {
		float3 u = tenBit ? float3(-0.1394936, -0.3600177, 0.4995112)
		                  : float3(-0.1390825, -0.3589567, 0.4980392);
		float3 v = tenBit ? float3(0.4995112, -0.4593363, -0.0401750)
		                  : float3(0.4980392, -0.4579826, -0.0400566);
		chroma = float2(dot(rgb, u), dot(rgb, v)) + (tenBit ? 0.5004888 : 0.5019608);
	} else {
		chroma = (rgb.br - Luma(rgb)) / float2(1.8556, 1.5748);
		chroma += tenBit ? 512.0 / 1023.0 : 128.0 / 255.0;
	}
	return Pack(chroma);
}

Texture2D<float4> blockStats : register(t1);

float2 FullChroma(float3 rgb, float luma) {
	return (rgb.br - luma) / float2(1.8556, 1.5748);
}

float4 ChromaStatsPS(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target {
	int2 p = 2 * int2(position.xy);
	float codeMax = tenBit ? 1023.0 : 255.0;
	float2 chroma = 0;
	float codes = 0;
	float3 first = 0;
	bool flat = true;
	[unroll]
	for (int i = 0; i < 4; ++i) {
		float3 rgb = ReadRgb(p + int2(i & 1, i >> 1));
		if (i == 0) {
			first = rgb;
		}
		flat = flat && all(rgb == first);
		float luma = Luma(rgb);
		chroma += FullChroma(rgb, luma);
		codes += floor(luma * codeMax + 0.5);
	}
	// Half precision represents every integer luma code exactly.
	return float4(chroma * 0.25, floor(codes * 0.25 + 0.5), flat);
}

// Keep these normalized-luma coefficients in sync with staging_yuv.glsl.
float4 ReconstructionWeights(float4 means, float y, float4 spatial) {
	float4 delta = 16.0 * (means - y);
	float4 w = spatial / (1.0 + delta * delta);
	w /= dot(w, 1.0);
	float mu = dot(w, means);
	float4 centered = means - mu;
	// Amplifying small differences from coding noise between block means discolors thin strokes.
	const float sigma = 6.0 / 255.0;
	float variance = dot(w, centered * centered);
	float slope = (y - mu) / (variance + sigma * sigma);
	return w * (1.0 + centered * slope);
}

float2 RefineChromaPS(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target {
	int2 block = int2(position.xy);
	uint width, height;
	blockStats.GetDimensions(width, height);
	int eyeWidth = width / 2;
	int2 lo = int2(block.x < eyeWidth ? 0 : eyeWidth, 0);
	int2 hi = lo + int2(eyeWidth, height) - 1;
	float codeMax = tenBit ? 1023.0 : 255.0;
	float invCodeMax = 1.0 / codeMax;

	float3 stats[9];
	bool flat = true;
	[unroll]
	for (int i = 0; i < 9; ++i) {
		int2 b = clamp(block + int2(i % 3, i / 3) - 1, lo, hi);
		float4 value = blockStats.Load(int3(b, 0));
		stats[i] = value.rgb;
		stats[i].z *= invCodeMax;
		flat = flat && value.w && all(stats[i] == stats[0]);
	}

	float2 numerator = 0;
	float denominator = 0;
	float2 first = 0;
	// Each quadrant shares four blocks. Keep the target first and permute the spatial weights.
	const float4 spatial[4] = {
		float4(9, 3, 3, 1), float4(3, 9, 1, 3), float4(3, 1, 9, 3), float4(1, 3, 3, 9)
	};
	[unroll]
	for (int q = 0; q < 4; ++q) {
		int2 corner = int2(q & 1, q >> 1);
		int2 dir = 2 * corner - 1;
		int2 step = clamp(block + dir, lo, hi) - block;
		bool2 edge = step == 0;
		// Clamped duplicates have the same sign, so their coefficients can be summed before abs.
		float4 match = float4(1, edge.x, edge.y, all(edge));
		float3 a = stats[4];
		float3 b = stats[4 + dir.x];
		float3 c = stats[4 + 3 * dir.y];
		float3 d = stats[4 + dir.x + 3 * dir.y];
		[unroll]
		for (int j = 0; j < 4; ++j) {
			int2 outer = int2(j & 1, j >> 1);
			bool outside = any(outer * edge);
			int2 p = 2 * block + corner + step * outer;
			float3 rgb = ReadRgb(p);
			float luma = Luma(rgb);
			float2 full = FullChroma(rgb, luma);
			if (q == 0 && j == 0) {
				first = full;
			}
			float y = floor(luma * codeMax + 0.5) * invCodeMax;
			float4 k = ReconstructionWeights(float4(a.z, b.z, c.z, d.z), y, spatial[j]);
			float2 prediction = float2(dot(k, float4(a.x, b.x, c.x, d.x)),
			                            dot(k, float4(a.y, b.y, c.y, d.y)));
			float coefficient = outside ? 0 : dot(k, match);
			numerator += coefficient * (full - prediction);
			denominator += abs(coefficient) * dot(abs(k), 1.0);
		}
	}

	// Avoid correcting half-float rounding error on a constant field.
	float2 chroma = flat ? first : stats[4].xy + 1.5 * numerator / max(denominator, 1e-6);
	return Pack(chroma + (tenBit ? 512.0 / 1023.0 : 128.0 / 255.0));
}
