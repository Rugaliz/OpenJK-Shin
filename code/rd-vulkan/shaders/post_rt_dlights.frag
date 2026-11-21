#version 460
#extension GL_EXT_ray_query : require
#extension GL_EXT_buffer_reference : require

// The shadows of up to four dynamic lights (sabers, blaster bolts, explosions: r_rayTracing), one in each channel, on
// the opaque surfaces of the view: traced once a pixel, at r_rtScale of the view's size, in the pause the characters'
// shadows make (vk_post.cpp), against the level and this frame's characters; the light passes of those surfaces read
// them (dlight.frag) instead of sending rays of their own. 1 where the light is seen, 0 where something is in between,
// 1 out of a light's reach. The rays are those of dlight.frag: to points spread along a light along a line, every other
// one first and the ones between only where they disagree, stopping short of the light (what it sits on, the hand on a
// saber's hilt, does not hide it).

struct Light {
	vec4 origin;	// xyz: its middle (world), w: its reach
	vec4 along;		// xyz: from the middle to an end (0 for a light at a point)
};
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Lights { Light l[]; };

layout(push_constant) uniform P {
	vec4 a; vec4 b; vec4 c; vec4 row0; vec4 row1; vec4 row2;
	Lights lights; uint count;
} p;
// a: proj [0] [5] [8] [9]; b: proj [10] [14], depth uv scale; c: depth uv bias; row0-2: from the eye to the world

layout(set = 0, binding = 0) uniform sampler2D uDepth;
layout(set = 0, binding = 3) uniform accelerationStructureEXT uScene;
#define RT_ALPHA_SET 0
#define RT_ALPHA_ATLAS 4
#define RT_ALPHA_DATA 5
#include "rt_alpha.glsl"

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

float depthAt(vec2 t) { return texture(uDepth, t * p.b.zw + p.c.xy).r; }
float viewZ(float depth) { return -p.b.y / (depth * 2.0 - 1.0 + p.b.x); }

// A ray query must get numbers (no NaN, no infinity), a direction that is not zero, and an end beyond its start:
// otherwise the GPU can hang (device lost).
bool rayOk(vec3 origin, vec3 dir, float tMin, float tMax)
{
	return !any(isnan(origin)) && !any(isinf(origin)) && !any(isnan(dir)) && !any(isinf(dir)) && dot(dir, dir) > 1e-12 &&
		tMax > tMin && !isinf(tMax);	// (false for a NaN tMax too)
}

// 1 if a ray from wPos (on a surface of normal n) gets to target, 0 if something is in between
float seenFrom(vec3 wPos, vec3 n, vec3 target)
{
	const float tMin = 0.5;
	vec3 d = target - wPos;
	float dist = length(d);
	if (dist - 12.0 <= tMin + 1.0) {
		return 1.0;	// (nothing in between worth a ray)
	}
	vec3 origin = wPos + (dot(n, d) < 0.0 ? -n : n);
	if (!rayOk(origin, d / dist, tMin, dist - 12.0)) return 1.0;
	rayQueryEXT query;
	rayQueryInitializeEXT(query, uScene, gl_RayFlagsTerminateOnFirstHitEXT, 0x07, origin, tMin, d / dist, dist - 12.0);
	RT_PROCEED(query)
	return rayQueryGetIntersectionTypeEXT(query, true) == gl_RayQueryCommittedIntersectionNoneEXT ? 1.0 : 0.0;
}

void main()
{
	float depth = depthAt(vUV);
	if (depth >= 1.0 || depth < 0.3) { outColor = vec4(1.0); return; }	// the sky, the weapon
	float z = viewZ(depth);
	vec2 ndc = vec2(vUV.x * 2.0 - 1.0, 1.0 - vUV.y * 2.0);
	vec4 eye = vec4(-(ndc.x + p.a.z) * z / p.a.x, -(ndc.y + p.a.w) * z / p.a.y, z, 1.0);
	vec3 world = vec3(dot(p.row0, eye), dot(p.row1, eye), dot(p.row2, eye));
	vec3 n = cross(dFdx(world), dFdy(world));
	n = dot(n, n) > 1e-12 ? normalize(n) : vec3(0.0, 0.0, 1.0);	// (no NaN into a ray query: the GPU can hang)
	vec3 toEye = vec3(p.row0.w, p.row1.w, p.row2.w) - world;
	if (dot(n, toEye) < 0.0) n = -n;
	float turn = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));

	vec4 seen = vec4(1.0);
	for (uint i = 0u; i < p.count && i < 4u; i++) {
		Light l = p.lights.l[i];
		float t = clamp(dot(world - l.origin.xyz, l.along.xyz) / max(dot(l.along.xyz, l.along.xyz), 1e-6), -1.0, 1.0);
		vec3 toLight = l.origin.xyz + l.along.xyz * t - world;
		float dist2 = dot(toLight, toLight);
		// how much of the light the surface gets, as in dlight.frag (without the texture): no rays where it is too
		// little to see (out of its reach, facing away, at the edge of its reach)
		float atten = 1.0 - dist2 / (l.origin.w * l.origin.w);
		float facing = smoothstep(0.0, 0.25, dot(n, toLight) * inversesqrt(max(dist2, 0.0001)));
		if (atten * facing < 0.01) {
			continue;
		}
		float s;
		if (dot(l.along.xyz, l.along.xyz) > 1e-6) {
			const int count = 8;
			vec3 start = l.origin.xyz - l.along.xyz, step = l.along.xyz * (2.0 / float(count));
			float first = 0.0;
			for (int k = 0; k < count; k += 2) first += seenFrom(world, n, start + step * (float(k) + turn));
			if (first == 0.0 || first == float(count / 2)) {
				s = first / float(count / 2);
			} else {
				s = first;
				for (int k = 1; k < count; k += 2) s += seenFrom(world, n, start + step * (float(k) + turn));
				s /= float(count);
			}
		} else {
			s = seenFrom(world, n, l.origin.xyz);
		}
		seen[i] = s;
	}
	outColor = seen;
}
