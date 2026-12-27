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

// One vector for each block of the generated image, and what is left of the difference
[numthreads(8, 8, 1)]
void Motion(uint3 id : SV_DispatchThreadID) {
	float2 center = (id.xy + 0.5) * BLOCK;
	float eye = EyeOf(center.x);
	float2 uv = center / size;
	float2 candidates[5];
	if (packedFlow) {
		float4 coarse = flow[0].SampleLevel(bilinear, uv, 0) * flowScale;
		float4 fine = flow[1].SampleLevel(bilinear, uv, 0) * flowScale;
		candidates[0] = -coarse.xy;
		candidates[1] = coarse.zw;
		candidates[2] = -fine.xy;
		candidates[3] = fine.zw;
	} else {
		candidates[0] = -flow[0].SampleLevel(bilinear, uv, 0).xy * flowScale;
		candidates[1] = flow[1].SampleLevel(bilinear, uv, 0).xy * flowScale;
		candidates[2] = -flow[2].SampleLevel(bilinear, uv, 0).xy * flowScale;
		candidates[3] = flow[3].SampleLevel(bilinear, uv, 0).xy * flowScale;
	}
	candidates[4] = float2(0, 0);
	float2 best = 0;
	float least = 1e9;
	[loop] for (uint k = 0; k < 5; ++k) {
		float cost = Cost(center, candidates[k], eye);
		if (cost < least) {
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
		if (cost < least) {
			least = cost;
			best = refined;
		}
	}
	output[id.xy] = float4(best, least, 0);
}

float3 Read(Texture2D<float4> image, float2 pixel, float eye) {
	float3 color = SampleSharp(image, bilinear, pixel, size, Low(eye), High(eye));
	return linearInput ? EncodeSrgb(color) : saturate(color);
}

float Largest(float3 v) { return max(max(v.r, v.g), v.b); }

[numthreads(8, 8, 1)]
void Compose(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint2(size))) return;
	float2 pixel = id.xy + 0.5;
	float eye = EyeOf(pixel.x);
	float2 grid = pixel / BLOCK - 0.5, f = frac(grid);
	int2 lo = int2(Low(eye) / BLOCK), hi = int2(High(eye) / BLOCK);
	float4 blocks[4];
	float weights[4], most = -1, cost = 0;
	float2 lead = 0;
	[unroll] for (int i = 0; i < 4; ++i) {
		int2 o = int2(i & 1, i >> 1);
		blocks[i] = motion[clamp(int2(floor(grid)) + o, lo, hi)];
		float near = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
		cost += near * blocks[i].z;
		weights[i] = near / (0.01 + blocks[i].z);
		if (weights[i] > most) {
			most = weights[i];
			lead = blocks[i].xy;
		}
	}
	// Do not average across the edge between two motions.
	float3 sum = float3(lead, 1) * 1e-6;
	[unroll] for (int j = 0; j < 4; ++j) {
		float2 off = blocks[j].xy - lead;
		sum += float3(blocks[j].xy, 1) * weights[j] * saturate(1.5 - dot(off, off));
	}
	float2 d = sum.xy / sum.z;

	float3 old = Read(previous, pixel - phase * d, eye), now = Read(current, pixel + (1 - phase) * d, eye);
	float3 soft = guide[id.xy].rgb, sharp = lerp(old, now, phase);
	if (linearInput) soft = EncodeSrgb(soft);
	float trust = saturate(1.5 - 12 * cost) * saturate(1.5 - 1.5 * Largest(abs(now - old)))
		* saturate(1.5 - 1.5 * Largest(abs(sharp - soft)));
	float3 color = lerp(soft, sharp, trust);
	output[id.xy] = float4(linearInput ? DecodeSrgb(color) : color, 1);
}
