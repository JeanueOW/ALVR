// Composes a generated image out of both game frames. LSFG mixes several soft samples of each, so that every
// generated image loses fine detail. Here its motion is refined until the two frames line up, then each is read
// once with a sharp filter. The image of LSFG stays where the frames disagree, for example next to moving edges.
#include "SampleSharp.hlsli"
#include "Srgb.hlsli"

Texture2D<float4> previous : register(t0); // already turned to the current orientation
Texture2D<float4> current : register(t1);
Texture2D<float4> flow[4] : register(t2); // LSFG 4: four RG views; LSFG 3: two RGBA views (xy=back, zw=fwd)
Texture2D<float4> motion : register(t6);
Texture2D<float4> guide : register(t7); // the image of LSFG
SamplerState bilinear : register(s0);
RWTexture2D<float4> output : register(u0);

cbuffer Params {
	float2 size; // of both eyes side by side
	float phase; // 0 is the previous frame, 1 the current one
	float flowScale; // pixels per unit of flow
	uint linearInput;
	uint packedFlow;
};

static const float BLOCK = 8;
static const float2 HALF_PIXEL = 0.5;

float EyeOf(float x) { return floor(x / (size.x * 0.5)); }
float2 Low(float eye) { return float2(eye * size.x * 0.5, 0) + HALF_PIXEL; }
float2 High(float eye) { return float2((eye + 1) * size.x * 0.5, size.y) - HALF_PIXEL; }

float Luma(Texture2D<float4> image, float2 pixel, float eye) {
	float luma = dot(image.SampleLevel(bilinear, clamp(pixel, Low(eye), High(eye)) / size, 0).rgb, float3(0.299, 0.587, 0.114));
	return linearInput ? sqrt(max(luma, 0)) : luma;
}

// How much the frames differ around a pixel of the generated image if the content moves by d.
float Cost(float2 pixel, float2 d, float eye) {
	float sum = 0;
	[loop] for (uint i = 0; i < 9; ++i) {
		float2 p = pixel + (float2(i % 3, i / 3) - 1) * 4;
		sum += abs(Luma(current, p + (1 - phase) * d, eye) - Luma(previous, p - phase * d, eye));
	}
	return sum / 9;
}

// One vector for each block of the generated image, what is left of the difference,
// and how far LSFG's own forward and backward refined flows disagree.
[numthreads(8, 8, 1)]
void Motion(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= (uint2(size) + 7) / 8)) return;
	float2 center = (id.xy + 0.5) * BLOCK;
	float eye = EyeOf(center.x);
	float2 uv = center / size;
	float2 fineBack, fineFwd, coarseBack, coarseFwd;
	if (packedFlow) {
		float4 coarse = flow[0].SampleLevel(bilinear, uv, 0) * flowScale;
		float4 fine = flow[1].SampleLevel(bilinear, uv, 0) * flowScale;
		coarseBack = -coarse.xy;
		coarseFwd = coarse.zw;
		fineBack = -fine.xy;
		fineFwd = fine.zw;
	} else {
		coarseBack = -flow[0].SampleLevel(bilinear, uv, 0).xy * flowScale;
		coarseFwd = flow[1].SampleLevel(bilinear, uv, 0).xy * flowScale;
		fineBack = -flow[2].SampleLevel(bilinear, uv, 0).xy * flowScale;
		fineFwd = flow[3].SampleLevel(bilinear, uv, 0).xy * flowScale;
	}
	float flowGap = length(fineBack - fineFwd);
	// Prefer LSFG's smooth refined consensus first so flat/textured static blocks do not
	// jitter between noisy coarse flow candidates on tiny luma noise.
	float2 candidates[6];
	candidates[0] = 0.5 * (fineBack + fineFwd);
	candidates[1] = fineBack;
	candidates[2] = fineFwd;
	candidates[3] = float2(0, 0);
	candidates[4] = coarseBack;
	candidates[5] = coarseFwd;
	float2 best = candidates[0];
	float least = Cost(center, best, eye);
	[loop] for (uint k = 1; k < 6; ++k) {
		float margin = k >= 4 ? 0.003 : 0.001;
		float cost = Cost(center, candidates[k], eye);
		if (cost + margin < least) {
			least = cost;
			best = candidates[k];
		}
	}
	[branch] if (least > 0.004) {
		// Two steps of Lucas and Kanade. LSFG tracks motion at a fraction of the resolution.
		float2 refined = best;
		[loop] for (uint n = 0; n < 2; ++n) {
			float3 h = float3(0.002, 0, 0.002);
			float2 r = 0;
			[loop] for (uint i = 0; i < 16; ++i) {
				float2 p = center + (float2(i % 4, i / 4) - 1.5) * 3.5;
				float2 now = p + (1 - phase) * refined, old = p - phase * refined;
				static const float2 X = float2(0.75, 0), Y = float2(0, 0.75);
				float4 a = float4(Luma(current, now + X, eye), Luma(current, now - X, eye),
					Luma(current, now + Y, eye), Luma(current, now - Y, eye));
				float4 b = float4(Luma(previous, old + X, eye), Luma(previous, old - X, eye),
					Luma(previous, old + Y, eye), Luma(previous, old - Y, eye));
				float2 slope = lerp(a.xz - a.yw, b.xz - b.yw, phase) / 1.5;
				float error = dot(a - b, 0.25);
				float weight = 1 / (1 + 400 * error * error);
				h += weight * float3(slope.x * slope.x, slope.x * slope.y, slope.y * slope.y);
				r += weight * error * slope;
			}
			refined -= clamp(float2(h.z * r.x - h.y * r.y, h.x * r.y - h.y * r.x) / (h.x * h.z - h.y * h.y), -1, 1);
		}
		float cost = Cost(center, refined, eye);
		if (cost + 0.001 < least) {
			least = cost;
			best = refined;
		}
	}
	output[id.xy] = float4(best, least, flowGap);
}

float3 Read(Texture2D<float4> image, float2 pixel, float eye) {
	float3 color = SampleSharp(image, bilinear, pixel, size, Low(eye), High(eye));
	return linearInput ? EncodeSrgb(color) : saturate(color);
}

float3 ReadGuide(int2 pos, int2 lo, int2 hi) {
	float3 color = guide[clamp(pos, lo, hi)].rgb;
	return linearInput ? EncodeSrgb(color) : color;
}

float Largest(float3 v) { return max(max(v.r, v.g), v.b); }

[numthreads(8, 8, 1)]
void Compose(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint2(size))) return;
	float2 pixel = id.xy + 0.5;
	float eye = EyeOf(pixel.x);
	float2 grid = pixel / BLOCK - 0.5, f = frac(grid);
	int2 base = int2(floor(grid));
	int2 lo = int2(Low(eye) / BLOCK), hi = int2(High(eye) / BLOCK);

	// Load the 4x4 block neighborhood once so every corner of the 2x2 bilinear cell sees
	// all 8 of its neighbors. Bilinearly interpolating each corner's max neighbor jump keeps
	// the transition across moving object silhouettes C0-smooth with zero 8x8 block edges.
	float4 m[4][4];
	[unroll] for (int dy = 0; dy < 4; ++dy) {
		[unroll] for (int dx = 0; dx < 4; ++dx) {
			m[dy][dx] = motion[clamp(base + int2(dx - 1, dy - 1), lo, hi)];
		}
	}

	float2 d = 0;
	float cost = 0, smoothGap = 0, smoothEdge = 0;
	[unroll] for (int i = 0; i < 4; ++i) {
		int cx = 1 + (i & 1), cy = 1 + (i >> 1);
		float4 b = m[cy][cx];
		float near = ((i & 1) ? f.x : 1 - f.x) * ((i >> 1) ? f.y : 1 - f.y);
		float2 dL = m[cy][cx - 1].xy - b.xy;
		float2 dR = m[cy][cx + 1].xy - b.xy;
		float2 dU = m[cy - 1][cx].xy - b.xy;
		float2 dD = m[cy + 1][cx].xy - b.xy;
		float jumpSq = max(max(dot(dL, dL), dot(dR, dR)), max(dot(dU, dU), dot(dD, dD)));
		d += near * b.xy;
		cost += near * b.z;
		smoothGap += near * b.w;
		smoothEdge += near * sqrt(jumpSq);
	}

	// Pixel-resolution forward/backward flow disagreement from LSFG's continuous refined flow.
	float2 uv = pixel / size;
	float pixelGap;
	if (packedFlow) {
		float4 fine = flow[1].SampleLevel(bilinear, uv, 0) * flowScale;
		pixelGap = length(-fine.xy - fine.zw);
	} else {
		float2 back = -flow[2].SampleLevel(bilinear, uv, 0).xy * flowScale;
		float2 fwd = flow[3].SampleLevel(bilinear, uv, 0).xy * flowScale;
		pixelGap = length(back - fwd);
	}
	float fbGap = max(smoothGap, pixelGap);

	int2 pLo = int2(Low(eye)), pHi = int2(High(eye));
	int2 p = int2(id.xy);
	float3 soft = ReadGuide(p, pLo, pHi);
	float3 softLo = soft, softHi = soft;
	float3 nL = ReadGuide(p + int2(-1, 0), pLo, pHi);
	float3 nR = ReadGuide(p + int2(1, 0), pLo, pHi);
	float3 nU = ReadGuide(p + int2(0, -1), pLo, pHi);
	float3 nD = ReadGuide(p + int2(0, 1), pLo, pHi);
	softLo = min(softLo, min(min(nL, nR), min(nU, nD)));
	softHi = max(softHi, max(max(nL, nR), max(nU, nD)));
	float softSpan = Largest(softHi - softLo);

	float3 old = Read(previous, pixel - phase * d, eye), now = Read(current, pixel + (1 - phase) * d, eye);
	float3 sharp = lerp(old, now, phase);

	float edgeTrust = saturate(1.75 - 0.375 * smoothEdge);
	float fbTrust = saturate(1.75 - 0.5 * fbGap);
	float tempDiff = Largest(abs(now - old));
	float tempTrust = saturate(1.5 - tempDiff / (0.06 + 0.75 * softSpan))
		* saturate(1.5 - 2.0 * tempDiff);
	float outOfBox = Largest(max(0, max(softLo - sharp, sharp - softHi)));
	float guideTrust = saturate(1.8 - outOfBox / (0.04 + 1.15 * softSpan))
		* saturate(1.5 - 1.5 * Largest(abs(sharp - soft)));

	float trust = saturate(1.5 - 12 * cost) * edgeTrust * fbTrust * tempTrust * guideTrust;
	float3 color = lerp(soft, sharp, trust);
	output[id.xy] = float4(linearInput ? DecodeSrgb(color) : color, 1);
}
