#version 450

// The ray traced shadows (of the characters; of the dynamic lights, one in each channel), traced and blurred at a
// smaller size (r_rtScale), brought to the size of the view: of the
// four traced pixels around a pixel, those at about its depth count (a joint bilateral upsample), so a shadow does not
// spill over the outline of a character onto what is behind it, nor what is behind onto the character.

layout(push_constant) uniform P { vec4 a; vec4 b; vec4 d; vec4 low; } p;
// a: proj [0] [5] [8] [9]; b: proj [10] [14]; d: depth uv scale, bias; low: the traced size (w, h), 1 / w, 1 / h

layout(set = 0, binding = 0) uniform sampler2D uDepth;
layout(set = 0, binding = 1) uniform sampler2D uShadow;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

float viewZ(vec2 t) { return -p.b.y / (texture(uDepth, t * p.d.xy + p.d.zw).r * 2.0 - 1.0 + p.b.x); }

void main()
{
	float z = viewZ(vUV);
	vec2 pos = vUV * p.low.xy - 0.5;
	vec2 base = floor(pos);
	vec2 f = pos - base;
	vec4 sum = vec4(0.0);
	float weights = 0.0;
	for (int j = 0; j < 2; j++) {
		for (int i = 0; i < 2; i++) {
			vec2 uv = clamp((base + vec2(i, j) + 0.5) * p.low.zw, 0.5 * p.low.zw, 1.0 - 0.5 * p.low.zw);
			float bilinear = (i == 0 ? 1.0 - f.x : f.x) * (j == 0 ? 1.0 - f.y : f.y);
			// (the same tolerance in depth as the blur: a few units, more far away)
			float near = max(1.0 - abs(viewZ(uv) - z) / (4.0 + 0.02 * abs(z)), 0.0);
			float w = bilinear * near + 1e-4 * bilinear;	// (none near: the plain bilinear value)
			sum += w * texture(uShadow, uv);
			weights += w;
		}
	}
	outColor = sum / max(weights, 1e-6);
}
