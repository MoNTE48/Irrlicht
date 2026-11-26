#version 310 es
precision mediump float;

// Alpha from: 0 vertex times texture, 1 texture, 2 vertex
#ifdef IRR_GLES
#define VARYING(n)
// Per draw, as one program serves a type with and without a texture
uniform bool useTexture;
const bool alphaTest = IRR_ALPHA_TEST != 0;
uniform int alphaSource;
#else
#define VARYING(n) layout(location = n)
layout(constant_id = 0) const bool useTexture = false;
layout(constant_id = 1) const bool alphaTest = false;
layout(constant_id = 3) const int alphaSource = 0;
#endif

// Fog and alpha reference
#ifdef IRR_GLES
struct Fog
#else
layout(set = 1, binding = 0) uniform Fog
#endif
{
	highp vec4 color;
	// 1 / (end - start) of the linear fog
	highp float scale;
	highp float end;
#ifdef IRR_GLES
	int mode;           // 0 none, 1 linear
#else
	uint mode;          // 0 none, 1 linear
#endif
	highp float alphaRef;
}
#ifdef IRR_GLES
;
uniform Fog
#endif
fog;

#ifdef IRR_GLES
uniform sampler2D tex;
#else
layout(set = 2, binding = 0) uniform sampler2D tex;
#endif

VARYING(0) in lowp vec4 vColor;
VARYING(1) in mediump vec2 vTexCoord;
VARYING(3) in mediump float vFog;

layout(location = 0) out vec4 fragColor;

void main()
{
	vec4 c = vColor;
	if (useTexture)
	{
		vec4 t = texture(tex, vTexCoord);
		c.rgb *= t.rgb;
		// A plain copy: the GE8300 compiler faults on specialization constant operations
		int source = alphaSource;
		if (source == 0)
			c.a *= t.a;
		else if (source == 1)
			c.a = t.a;
	}

	// OpenGL keeps what is greater than the reference
	if (alphaTest && c.a <= fog.alphaRef)
		discard;

#ifndef IRR_2D
	if (int(fog.mode) != 0)
		c.rgb = mix(fog.color.rgb, c.rgb, clamp((fog.end - vFog) * fog.scale, 0.0, 1.0));
#endif

	fragColor = c;
}
