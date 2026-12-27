// Catmull-Rom from five bilinear samples. Bilinear filtering alone blurs an image that moved by half a pixel.
// All positions are in pixels. Nothing outside lo and hi is read.
float3 SampleSharp(Texture2D<float4> image, SamplerState bilinear, float2 pixel, float2 size, float2 lo, float2 hi) {
	pixel = clamp(pixel, lo, hi);
	float2 c = floor(pixel - 0.5) + 0.5, f = pixel - c;
	float2 w0 = f * (-0.5 + f * (1 - 0.5 * f));
	float2 w2 = f * (0.5 + f * (2 - 1.5 * f));
	float2 w3 = f * f * (-0.5 + 0.5 * f);
	float2 w = 1 - w0 - w3;
	float2 a = clamp(c - 1, lo, hi) / size, b = clamp(c + w2 / w, lo, hi) / size, d = clamp(c + 2, lo, hi) / size;
	float3 sum = image.SampleLevel(bilinear, b, 0).rgb * (w.x * w.y)
		+ image.SampleLevel(bilinear, float2(b.x, a.y), 0).rgb * (w.x * w0.y)
		+ image.SampleLevel(bilinear, float2(b.x, d.y), 0).rgb * (w.x * w3.y)
		+ image.SampleLevel(bilinear, float2(a.x, b.y), 0).rgb * (w0.x * w.y)
		+ image.SampleLevel(bilinear, float2(d.x, b.y), 0).rgb * (w3.x * w.y);
	return max(0, sum / (w.x * w.y + w.x * (w0.y + w3.y) + w.y * (w0.x + w3.x)));
}
