#include "AreaAverage.hlsli"

cbuffer FrameRenderParams {
	float encodingGamma;
	float _padding0;
	float _padding1;
	float _padding2;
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
float4 SampleLayer(Texture2D<float4> tex, float2 uv, float2 dx, float2 dy) {
	uint2 size;
	tex.GetDimensions(size.x, size.y);
	float4 color = 0;
	float2 span = max(abs(dx), abs(dy)) * size;
	[branch]
	if (any(span > 1.0 + 1.0 / 64.0)) {
		float2 center = uv * size;
		float2 halfSpan = 0.5 * clamp(span, 1.0, 8.0);
		color = AreaAverage(tex, center - halfSpan, center + halfSpan, size, false);
	} else {
		color = tex.SampleGrad(samLinear, uv, dx, dy);
	}
	return color;
}

float4 PS(PS_INPUT input) : SV_Target
{
	float4 color = float4(1.0, 0.0, 0.0, 1.0);
	uint correctionType = (input.View >> 1) & 0xF;
	uint shouldClamp = (input.View >> 5);

	float2 dx = ddx(input.Tex);
	float2 dy = ddy(input.Tex);
	if ((input.View & 1) == 1) {
		color = SampleLayer(txRight, input.Tex, dx, dy);
	}
	else {
		color = SampleLayer(txLeft, input.Tex, dx, dy);
	}
	
	if (shouldClamp == (uint)1) {
		color = clamp(color, 0.0, 1.0);
	}

	color = EncodingLinearToNonlinearRGB(color, encodingGamma);

	if (correctionType == (uint)1) { // Left View sRGB
		color = LinearToNonlinearRGB(color, SRGB_GAMMA_TO_NONLINEAR);
	}
	else if (correctionType == (uint)2) { // Left View non-HDR linear
		color = NonlinearToLinearRGB(color, SRGB_GAMMA_TO_LINEAR);
	}
	if (shouldClamp == (uint)2) {
		color = clamp(color, 0.0, 1.0);
	}

	return color;
};