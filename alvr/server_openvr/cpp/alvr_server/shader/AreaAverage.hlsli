float2 SnapToTexel(float2 edge) {
	float2 nearest = round(edge);
	return abs(nearest - edge) < 0.01 ? nearest : edge;
}

float4 AreaAverage(Texture2D<float4> tex, float2 lo, float2 hi, int2 size, bool mirror) {
	lo = SnapToTexel(lo);
	hi = SnapToTexel(hi);
	int2 first = int2(floor(lo));
	int2 end = int2(ceil(hi));

	// Only the right eye of a side-by-side texture uses mirrored coordinates.
	int xOrigin = mirror ? 2 * size.x - 1 : 0;
	int xStep = mirror ? -1 : 1;
	float4 sum = 0;
	[branch]
	if (all(end == first + 1)) {
		int2 pos = clamp(first, 0, size - 1);
		sum = tex.Load(int3(xOrigin + xStep * pos.x, pos.y, 0));
	} else {
		[loop]
		for (int y = first.y; y < end.y; ++y) {
			float wy = min(hi.y, y + 1) - max(lo.y, y);
			int sy = clamp(y, 0, size.y - 1);
			[loop]
			for (int x = first.x; x < end.x; ++x) {
				float wx = min(hi.x, x + 1) - max(lo.x, x);
				int sx = xOrigin + xStep * clamp(x, 0, size.x - 1);
				sum += tex.Load(int3(sx, sy, 0)) * (wx * wy);
			}
		}
		float2 span = hi - lo;
		sum /= span.x * span.y;
	}
	return sum;
}
