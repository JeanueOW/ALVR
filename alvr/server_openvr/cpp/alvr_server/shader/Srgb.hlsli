float3 EncodeSrgb(float3 color) {
	color = saturate(color);
	return color <= 0.0031308 ? 12.92 * color : 1.055 * pow(color, 1.0 / 2.4) - 0.055;
}
