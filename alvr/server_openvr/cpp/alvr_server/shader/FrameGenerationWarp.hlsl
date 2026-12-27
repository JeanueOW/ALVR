#include "SampleSharp.hlsli"
#include "Srgb.hlsli"

Texture2D<float4> previous : register(t0);
Texture2D<float4> current : register(t1);
SamplerState bilinear : register(s0);
RWTexture2D<float4> warped : register(u0);

struct Eye {
	float4 rotation[3];
	float4 tangents; // left, top, right, bottom (positive down)
	float2 oldShift;
	float2 newShift;
};
cbuffer Warp {
	Eye eyes[2];
	float2 eyeSize;
	float2 eyeSizeRatio;
	float2 centerSize;
	float2 edgeRatio;
	uint detectUI;
	uint linearInput;
	uint foveated;
};

// Both outer bands follow the same quadratic measured from their nearest edge.
float2 ToView(float2 pixel, uint eye) {
	float2 uv = pixel / eyeSize - float2(eye, 0);
	if (!foveated) return uv;
	if (eye) uv.x = 1 - uv.x;
	float2 scale = 1 + (edgeRatio - 1) * centerSize;
	float2 u = saturate(uv / eyeSizeRatio) * scale;
	float2 lo = (1 - centerSize) * (1 + eyes[eye].newShift) * 0.5;
	float2 hi = 1 - centerSize - lo;
	float2 k = 1 - 1 / edgeRatio;
	float2 d = scale - u;
	uv = u < lo ? u * (1 + k * (1 - u / max(lo, 1e-6))) :
		d < hi ? 1 - d * (1 + k * (1 - d / max(hi, 1e-6))) : u / edgeRatio + k * lo;
	if (eye) uv.x = 1 - uv.x;
	return uv;
}

float2 ToPixel(float2 uv, uint eye, float2 shift) {
	if (foveated) {
		if (eye) uv.x = 1 - uv.x;
		float2 scale = 1 + (edgeRatio - 1) * centerSize;
		float2 lo = (1 - centerSize) * (1 + shift) * 0.5;
		float2 hi = 1 - centerSize - lo;
		float2 k = 1 - 1 / edgeRatio;
		float2 band = uv < lo ? lo : hi;
		float2 d = uv < lo ? uv : 1 - uv;
		// Rationalized root is stable even when the edge ratio is close to one.
		float2 b = 1 + k;
		float2 u = 2 * d / (b + sqrt(max(0, b * b - 4 * k * d / max(band, 1e-6))));
		uv = (uv < lo ? u : 1 - uv < hi ? scale - u : (uv - k * lo) * edgeRatio)
			* eyeSizeRatio / scale;
		if (eye) uv.x = 1 - uv.x;
	}
	return float2(eye * eyeSize.x, 0) + clamp(uv * eyeSize, 0.5, eyeSize - 0.5);
}

float4 ReadPrevious(float2 pixel) {
	return previous.SampleLevel(bilinear, pixel / (eyeSize * float2(2, 1)), 0);
}

float3 DisplayColor(float3 rgb) {
	return linearInput ? EncodeSrgb(rgb) : rgb;
}

bool Similar(float3 a, float3 b, float limit) {
	return all(abs(a - b) <= limit / 255);
}

// What the previous frame showed at this place of the display.
float3 Unrotated(float2 pixel, uint eye) {
	float4 old = previous[pixel];
	[branch] if (any(eyes[eye].oldShift != eyes[eye].newShift))
		old = ReadPrevious(ToPixel(ToView(pixel, eye), eye, eyes[eye].oldShift));
	return DisplayColor(old.rgb);
}

// A HUD keeps its outline on the display while the head turns. The outline divides the surroundings of
// a pixel into those of its color and those of a clearly different one, equally in both frames.
bool HeadLocked(float2 pixel, float3 world, float radius, uint eye) {
	float2 origin = float2(eye * eyeSize.x, 0) + 0.5, last = origin + eyeSize - 1;
	// The blended edge of a HUD changes with the world behind it. Start from the neighbor least like that.
	float3 color = world;
	float2 start = pixel;
	[loop] for (int n = 0; n < 5; ++n) {
		float2 p = clamp(pixel + (n ? float2(n & 1, n >> 1 & 1) * 2 - 1 : 0), origin, last);
		float3 old = Unrotated(p, eye);
		if (dot(abs(old - world), 1) > dot(abs(color - world), 1)) {
			color = old;
			start = p;
		}
	}
	if (!Similar(color, DisplayColor(current[start].rgb), 2)) return false;
	uint inside = 0, outside = 0, changed = 0;
	[loop] for (uint i = 0; i < 32; ++i) {
		float2 turn;
		sincos(2.4 * i, turn.x, turn.y);
		float2 p = clamp(start + turn * (1 + radius * i * i / 1024), origin, last);
		float3 now = DisplayColor(current[p].rgb), before = Unrotated(p, eye);
		bool2 same = bool2(Similar(color, now, 8), Similar(color, before, 8));
		bool2 other = bool2(!Similar(color, now, 32), !Similar(color, before, 32));
		inside += all(same);
		outside += all(other);
		changed += any(same) && any(other);
	}
	return min(inside, outside) >= 4 && changed <= 3;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= uint(eyeSize.x * 2) || id.y >= uint(eyeSize.y)) return;
	uint eye = id.x >= uint(eyeSize.x);
	float2 pixel = id.xy + 0.5;
	float2 uv = ToView(pixel, eye);
	float4 t = eyes[eye].tangents;
	float3 v = float3(lerp(t.xy, t.zw, uv) * float2(1, -1), -1);
	float3 dir = float3(dot(eyes[eye].rotation[0].xyz, v), dot(eyes[eye].rotation[1].xyz, v),
		dot(eyes[eye].rotation[2].xyz, v));
	float2 source = (dir.xy * float2(1, -1) / -dir.z - t.xy) / (t.zw - t.xy);
	float4 now = current[id.xy];
	if (dir.z >= 0 || any(source < 0) || any(source > 1)) {
		warped[id.xy] = now;
		return;
	}
	float2 from = ToPixel(source, eye, eyes[eye].oldShift), origin = float2(eye * eyeSize.x, 0);
	float4 result = float4(SampleSharp(previous, bilinear, from, eyeSize * float2(2, 1), origin + 0.5,
		origin + eyeSize - 0.5), 1);
	float shift = distance(from, pixel);
	float3 world = DisplayColor(result.rgb), color = DisplayColor(now.rgb);
	[branch] if (detectUI && shift > 1 && !Similar(world, color, 8)) {
		// Keep the HUD in place and remove the copy of it that turned along with the world.
		float radius = clamp(2 * shift, 12, 96);
		float2 place[2] = { pixel, ToPixel(source, eye, eyes[eye].newShift) };
		float3 behind[2] = { world, color };
		[loop] for (int i = 0; i < 2; ++i) {
			if (HeadLocked(place[i], behind[i], radius, eye)) {
				result = now;
				break;
			}
		}
	}
	warped[id.xy] = result;
}
