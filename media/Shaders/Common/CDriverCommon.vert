#version 310 es
// Fixed pipeline of the Metal, Vulkan and OpenGL ES drivers; inputs numbered as
// E_VERTEX_ATTRIBUTES. OpenGL ES loads it as GLSL ES 3.00 with IRR_GLES: plain uniforms, varyings
// by name
precision highp float;

#ifdef IRR_GLES
#define VARYING(n)
#else
#define VARYING(n) layout(location = n)
#endif

layout(location = 0) in vec3 inPosition;
layout(location = 2) in vec4 inColor;
layout(location = 3) in vec2 inTexCoord;

#ifdef IRR_GLES
struct Uniforms
#else
layout(set = 0, binding = 0) uniform Uniforms
#endif
{
	mat4 worldViewProj;
	mat4 worldView;
#if 0
	// Lit colour from the material, 0 when unlit
	vec4 lit;
	// Vertex colour's weight in the lit colour, 1 when unlit
	vec4 litByVertex;
	// First layer's texture matrix: rows over (u, v, 1)
	vec4 textureRows[2];
#endif
}
#ifdef IRR_GLES
;
uniform Uniforms
#endif
uniforms;

// Same position for a vertex in every pipeline
invariant gl_Position;

#ifdef IRR_GLES
// -1 while a texture is the target, so that its rows lie top down as on Metal and Vulkan
uniform float irrFlipY;
#endif

#ifdef IRR_PRE_ROTATION
// Turn of a screen drawn pre-rotated: 1 by 90 degrees, -1 by 270
layout(push_constant) uniform PreRotation
{
	int turn;
} preRotation;
#endif

VARYING(0) out lowp vec4 vColor;
VARYING(1) out mediump vec2 vTexCoord;
// Eye distance in mediump: in highp it costs Adreno 4xx ~5 % of a frame
VARYING(3) out mediump float vFog;

void main()
{
	gl_Position = uniforms.worldViewProj * vec4(inPosition, 1.0);
#ifdef IRR_GLES
	gl_PointSize = 1.0;
	gl_Position.y *= irrFlipY;
#endif
#ifdef IRR_PRE_ROTATION
	if (preRotation.turn != 0)
		gl_Position.xy = gl_Position.yx * vec2(preRotation.turn, -preRotation.turn);
#endif
	// SColor sits in memory as B, G, R, A
	vec4 color = inColor.bgra;
#if 0
	// OpenGL's lit colour with no lights
	vColor = vec4(clamp(uniforms.lit.rgb + color.rgb * uniforms.litByVertex.rgb, 0.0, 1.0),
			mix(uniforms.lit.a, color.a, uniforms.litByVertex.a));
	vTexCoord = vec2(dot(uniforms.textureRows[0].xyz, vec3(inTexCoord, 1.0)),
			dot(uniforms.textureRows[1].xyz, vec3(inTexCoord, 1.0)));
#endif
	vColor = color;
	vTexCoord = inTexCoord;
	// Range fog: distance from the eye, not depth
#ifdef IRR_2D
	vFog = 0.0;
#else
	vFog = length((uniforms.worldView * vec4(inPosition, 1.0)).xyz);
#endif
}
