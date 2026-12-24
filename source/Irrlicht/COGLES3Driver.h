// Copyright (C) 2026 Maksym H.
// Copyright (C) 2017 Michael Zeilfelder
// Copyright (C) 2014-2015 Patryk Nadrowski
// Copyright (C) 2009-2010 Amundis
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in Irrlicht.h

#ifndef IRR_C_OGLES3_DRIVER_H_INCLUDED
#define IRR_C_OGLES3_DRIVER_H_INCLUDED

#include "IrrCompileConfig.h"

#include "SIrrCreationParameters.h"

namespace irr
{
	class CIrrDeviceSDL;
}

#ifdef _IRR_COMPILE_WITH_OGLES2_

#include "CNullDriver.h"
#include "EDriverFeatures.h"
#include "fast_atof.h"
#include "IContextManager.h"
#include "CDriverCommon.h"

#if defined(_IRR_COMPILE_WITH_ANGLE_)
// ANGLE's own headers; the platform's would resolve to the system driver.
#define GL_GLEXT_PROTOTYPES 1
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <EGL/eglplatform.h>
#elif defined(_IRR_IOS_PLATFORM_)
#include <OpenGLES/ES3/gl.h>
#include <OpenGLES/ES3/glext.h>
#elif defined(_IRR_COMPILE_WITH_ANDROID_DEVICE_)
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <EGL/eglplatform.h>
#elif defined(_IRR_EMSCRIPTEN_PLATFORM_)
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <EGL/eglplatform.h>
#else
#if defined(_IRR_OGLES2_USE_EXTPOINTER_)
	#define GL_GLEXT_PROTOTYPES 1
	#define GLX_GLXEXT_PROTOTYPES 1
#endif
#include <GLES3/gl3.h>
#include <EGL/eglplatform.h>
#if defined(_IRR_OGLES2_USE_EXTPOINTER_)
#include "gles2-ext.h"
#endif
#endif

#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

#ifndef GL_APIENTRY
#define GL_APIENTRY
#endif

// FBO definitions.

#define GL_FRAMEBUFFER_INCOMPLETE_READ_BUFFER 1
#define GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER 2
#define GL_FRAMEBUFFER_INCOMPLETE_FORMATS 3

// to check if this header is in the current compile unit (different GL implementation used
// different "GLCommon" headers in Irrlicht
#define IRR_COMPILE_GLES2_COMMON

#include "COpenGLCoreFeature.h"

#if defined(_IRR_WINDOWS_API_)
// include windows headers for HWND
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#ifdef _MSC_VER
#pragma comment(lib, "libGLESv2.lib")
#endif

namespace irr
{
namespace video
{

	// Forward declarations.

	template <class TOpenGLDriver>
	class COpenGLCoreTexture;

	template <class TOpenGLDriver, class TOpenGLTexture>
	class COpenGLCoreRenderTarget;

	template <class TOpenGLDriver, class TOpenGLTexture>
	class COpenGLCoreCacheHandler;

	class COGLES3Driver;
	using COGLES3Texture = COpenGLCoreTexture<COGLES3Driver>;
	using COGLES3RenderTarget = COpenGLCoreRenderTarget<COGLES3Driver, COGLES3Texture>;
	using COGLES3CacheHandler = COpenGLCoreCacheHandler<COGLES3Driver, COGLES3Texture>;

	class COGLES3ExtensionHandler
	{
	public:
		// The extensions the driver asks about, found once at start
		enum EOGLESFeatures
		{
			// One per OGLESFeatureStrings entry, in the same order
			IRR_GL_APPLE_texture_format_BGRA8888,
			IRR_GL_EXT_buffer_storage,
			IRR_GL_EXT_color_buffer_float,
			IRR_GL_EXT_color_buffer_half_float,
			IRR_GL_EXT_draw_elements_base_vertex,
			IRR_GL_EXT_float_blend,
			IRR_GL_EXT_texture_filter_anisotropic,
			IRR_GL_EXT_texture_format_BGRA8888,
			IRR_GL_EXT_texture_view,
			IRR_GL_IMG_texture_format_BGRA8888,
			IRR_GL_OES_draw_elements_base_vertex,
			IRR_GL_OES_texture_float_linear,
			IRR_GL_OES_texture_view,
			IRR_OGLES_Feature_Count
		};

		const COpenGLCoreFeature& getFeature() const
		{
			return Feature;
		}

		bool queryGLESFeature(EOGLESFeatures feature) const
		{
			return FeatureAvailable[feature];
		}

		void initExtensions();

		bool queryFeature(video::E_VIDEO_DRIVER_FEATURE feature) const
		{
			switch (feature)
			{
			case EVDF_RENDER_TO_TARGET:
			case EVDF_HARDWARE_TL:
			case EVDF_MULTITEXTURE:
			case EVDF_BILINEAR_FILTER:
			case EVDF_MIP_MAP:
			case EVDF_MIP_MAP_AUTO_UPDATE:
			case EVDF_VERTEX_SHADER_1_1:
			case EVDF_PIXEL_SHADER_1_1:
			case EVDF_PIXEL_SHADER_1_2:
			case EVDF_PIXEL_SHADER_2_0:
			case EVDF_VERTEX_SHADER_2_0:
			case EVDF_ARB_GLSL:
			case EVDF_TEXTURE_NSQUARE:
			case EVDF_TEXTURE_NPOT:
			case EVDF_FRAMEBUFFER_OBJECT:
			case EVDF_VERTEX_BUFFER_OBJECT:
			case EVDF_COLOR_MASK:
			case EVDF_POLYGON_OFFSET:
			case EVDF_BLEND_OPERATIONS:
			case EVDF_BLEND_SEPARATE:
			case EVDF_TEXTURE_MATRIX:
			case EVDF_TEXTURE_CUBEMAP:
			case EVDF_SHADER_SKINNING:
				return true;
			case EVDF_ARB_VERTEX_PROGRAM_1:
			case EVDF_ARB_FRAGMENT_PROGRAM_1:
			case EVDF_GEOMETRY_SHADER:
			case EVDF_MULTIPLE_RENDER_TARGETS:
			case EVDF_MRT_BLEND:
			case EVDF_MRT_COLOR_MASK:
			case EVDF_MRT_BLEND_FUNC:
			case EVDF_OCCLUSION_QUERY:
				return false;
			case EVDF_TEXTURE_COMPRESSED_ETC2:
				return false;
			case EVDF_TEXTURE_2D_ARRAY:
				return TextureArrays;
			case EVDF_TEXTURE_2D_ARRAY_SLOW_ALPHA_TEST:
				return SlowAlphaTestArrays;
			case EVDF_STENCIL_BUFFER:
				return StencilBuffer;
			case EVDF_RENDER_TO_FLOAT_TEXTURE:
				return FeatureAvailable[IRR_GL_EXT_color_buffer_float];
			default:
				return false;
			}
		}

		inline void irrGlActiveTexture(GLenum texture)
		{
			glActiveTexture(texture);
		}

		inline void irrGlCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
			GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const void* data)
		{
			glCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize,
				data);
		}

		inline void irrGlCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset,
			GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize,
			const void* data)
		{
			glCompressedTexSubImage2D(target, level, xoffset, yoffset, width, height, format,
				imageSize, data);
		}

		inline void irrGlUseProgram(GLuint prog)
		{
			glUseProgram(prog);
		}

		inline void irrGlBindFramebuffer(GLenum target, GLuint framebuffer)
		{
			glBindFramebuffer(target, framebuffer);
		}

		inline void irrGlDeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
		{
			glDeleteFramebuffers(n, framebuffers);
		}

		inline void irrGlGenFramebuffers(GLsizei n, GLuint *framebuffers)
		{
			glGenFramebuffers(n, framebuffers);
		}

		inline GLenum irrGlCheckFramebufferStatus(GLenum target)
		{
			return glCheckFramebufferStatus(target);
		}

		inline void irrGlFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget,
			GLuint texture, GLint level)
		{
			glFramebufferTexture2D(target, attachment, textarget, texture, level);
		}

		inline void irrGlGenerateMipmap(GLenum target)
		{
			glGenerateMipmap(target);
		}

		inline void irrGlTexImage3D(GLenum target, GLint level, GLint internalformat,
			GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type,
			const void* data)
		{
			pGlTexImage3D(target, level, internalformat, width, height, depth, border, format, type,
				data);
		}

		//! Arrays without levels get immutable storage that 2D textures can view a layer of
		bool hasTextureViews() const { return TextureViews; }

		inline void irrGlTexStorage3D(GLenum target, GLsizei levels, GLenum internalformat,
			GLsizei width, GLsizei height, GLsizei depth)
		{
			pGlTexStorage3D(target, levels, internalformat, width, height, depth);
		}

		inline void irrGlTextureView(GLuint texture, GLenum target, GLuint origtexture,
			GLenum internalformat, GLuint layer)
		{
			pGlTextureView(texture, target, origtexture, internalformat, 0, 1, layer, 1);
		}

		inline void irrGlTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
			GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type,
			const void* data)
		{
			pGlTexSubImage3D(target, level, xoffset, yoffset, zoffset, width, height, depth, format,
				type, data);
		}

		inline void irrGlDrawBuffer(GLenum mode)
		{
		}

		inline void irrGlDrawBuffers(GLsizei n, const GLenum *bufs)
		{
		}

		inline void irrGlBlendFuncSeparate(GLenum sfactorRGB, GLenum dfactorRGB,
			GLenum sfactorAlpha, GLenum dfactorAlpha)
		{
			glBlendFuncSeparate(sfactorRGB, dfactorRGB, sfactorAlpha, dfactorAlpha);
		}

		inline void irrGlBlendEquation(GLenum mode)
		{
			glBlendEquation(mode);
		}

		inline void irrGlEnableIndexed(GLenum target, GLuint index)
		{
		}

		inline void irrGlDisableIndexed(GLenum target, GLuint index)
		{
		}

		inline void irrGlColorMaskIndexed(GLuint buf, GLboolean r, GLboolean g, GLboolean b,
			GLboolean a)
		{
		}

		inline void irrGlBlendFuncIndexed(GLuint buf, GLenum src, GLenum dst)
		{
		}

		inline void irrGlBlendFuncSeparateIndexed(GLuint buf, GLenum srcRGB, GLenum dstRGB,
			GLenum srcAlpha, GLenum dstAlpha)
		{
		}

		inline void irrGlBlendEquationIndexed(GLuint buf, GLenum mode)
		{
		}

		inline void irrGlBlendEquationSeparateIndexed(GLuint buf, GLenum modeRGB, GLenum modeAlpha)
		{
		}

	protected:
		const char* getFeatureString(size_t index) const
		{
			// Extension names from https://www.khronos.org/registry/OpenGL/index_es.php
			// One for each EOGLESFeatures
			static const char* const OGLESFeatureStrings[IRR_OGLES_Feature_Count] =
			{
				"GL_APPLE_texture_format_BGRA8888",
				"GL_EXT_buffer_storage",
				"GL_EXT_color_buffer_float",
				"GL_EXT_color_buffer_half_float",
				"GL_EXT_draw_elements_base_vertex",
				"GL_EXT_float_blend",
				"GL_EXT_texture_filter_anisotropic",
				"GL_EXT_texture_format_BGRA8888",
				"GL_EXT_texture_view",
				"GL_IMG_texture_format_BGRA8888",
				"GL_OES_draw_elements_base_vertex",
				"GL_OES_texture_float_linear",
				"GL_OES_texture_view",
			};

			return OGLESFeatureStrings[index];
		}


		void getGLVersion()
		{
			Version = 0;
			s32 multiplier = 100;

			const GLubyte* str = glGetString(GL_VERSION);
			
			if (!str)
				return;
				
			std::string version((const char*)str);

			for (u32 i = 0; i < version.size(); ++i)
			{
				if (version[i] >= '0' && version[i] <= '9')
				{
					if (multiplier > 1)
					{
						Version += static_cast<u16>(core::floor32(atof(&(version[i]))) * multiplier);
						multiplier /= 10;
					}
					else
					{
						break;
					}
				}
			}
		}

		void getGLExtensions()
		{
			const GLubyte* tmp = glGetString(GL_EXTENSIONS);
			
			if (!tmp)
				return;
				
			std::string str = (const char*)tmp;
			os::Printer::log(str.c_str());

			str += ' ';
			const u32 size = (u32)str.size();
			c8* p = str.data();

			for (u32 i=0; i<size; ++i)
			{
				if (str[i] == ' ')
				{
					str[i] = 0;
					if (*p)
						for (size_t j=0; j<IRR_OGLES_Feature_Count; ++j)
						{
							if (!strcmp(getFeatureString(j), p))
							{
								FeatureAvailable[j] = true;
								break;
							}
						}

					p = p + strlen(p) + 1;
				}
			}
		}


		COpenGLCoreFeature Feature;

		u16 Version = 0;
		u8 MaxAnisotropy = 1;
		u32 MaxTextureSize = 1;
		bool StencilBuffer = false;
		bool FeatureAvailable[IRR_OGLES_Feature_Count] = {};

		//! The entry points of array textures
		bool TextureArrays = false;
		bool TextureViews = false;
		u32 MaxArrayLayers = 0;

		void (GL_APIENTRY *pGlTexStorage3D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei) =
			nullptr;
		void (GL_APIENTRY *pGlTextureView)(GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint,
			GLuint) = nullptr;
		void (GL_APIENTRY *pGlTexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint,
			GLenum, GLenum, const void*) = nullptr;
		void (GL_APIENTRY *pGlTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei,
			GLsizei, GLenum, GLenum, const void*) = nullptr;

		//! Alpha-tested tiles draw slower from arrays than from their own textures
		bool SlowAlphaTestArrays = false;

		//! Adreno draws bins in GMEM: depth and stencil are cleared together, dropped at the end
		bool GmemBins = false;
		void (GL_APIENTRY *pGlInvalidateFramebuffer)(GLenum, GLsizei, const GLenum*) = nullptr;
		void (GL_APIENTRY *pGlDrawRangeElements)(GLenum, GLuint, GLuint, GLsizei, GLenum,
			const void*) = nullptr;

		bool MeshBatches = false;
		//! GL_EXT_buffer_storage: pools stay mapped, written in place
		void (GL_APIENTRY *pGlBufferStorage)(GLenum, GLsizeiptr, const void*, GLbitfield) = nullptr;
		void* (GL_APIENTRY *pGlMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;

		//! Static triangle lists go into the shared pools of CDriverMeshBuffers, drawn with a base
		//! vertex, their chunks reused once a fence says no frame reads them
		bool SharedPools = false;
		void (GL_APIENTRY *pGlDrawRangeElementsBaseVertex)(GLenum, GLuint, GLuint, GLsizei, GLenum,
			const void*, GLint) = nullptr;
		GLsync (GL_APIENTRY *pGlFenceSync)(GLenum, GLbitfield) = nullptr;
		GLenum (GL_APIENTRY *pGlClientWaitSync)(GLsync, GLbitfield, GLuint64) = nullptr;
		void (GL_APIENTRY *pGlDeleteSync)(GLsync) = nullptr;

		bool SplitPositions = false;
	};

	class COGLES3MaterialRenderer;
	class COGLES3Renderer2D;
	struct SOGLES3Program;

	class COGLES3Driver : public CDriverCommon<COGLES3MaterialRenderer, SOGLES3Program>,
		public COGLES3ExtensionHandler,
		protected SDriverFrames
	{
		friend class COpenGLCoreTexture<COGLES3Driver>;
		friend IVideoDriver* createOGLES3Driver(const SIrrlichtCreationParameters& params,
			io::IFileSystem* io, CIrrDeviceSDL* device, IContextManager* contextManager);

	public:

#ifdef _IRR_COMPILE_WITH_SDL_DEVICE_
		COGLES3Driver(const SIrrlichtCreationParameters& params, io::IFileSystem* io,
			CIrrDeviceSDL* device, IContextManager* contextManager);
#endif

		//! destructor
		virtual ~COGLES3Driver() IRR_OVERRIDE;

		virtual bool beginScene(u16 clearFlag, SColor clearColor = SColor(255, 0, 0, 0), f32 clearDepth = 1.f, u8 clearStencil = 0,
			const SExposedVideoData& videoData = SExposedVideoData(), core::rect<s32>* sourceRect = nullptr) IRR_OVERRIDE;

		virtual bool endScene() IRR_OVERRIDE;

		bool makeTextureView(ITexture* texture, ITexture* array, u32 layer) IRR_OVERRIDE;

		//! Memory of the shared pools: pools in ranges of mapped arenas, a buffer per mesh that
		//! outgrows the largest chunk
		struct SMeshStore : public CDriverArenas<SMeshStore, GLuint>
		{
			static constexpr u32 Frames = 4;
			//! Blocks of the frame's ring and the end of each that only 2D takes
			static constexpr u32 RingBytes = 512 << 10;
			static constexpr u32 Ring2DBytes = 128 << 10;

			bool makeArena(GLuint& buffer, u8*& mapped, u32 bytes)
			{
				return map(buffer, mapped, bytes, true);
			}

			//! A buffer mapped for good, readable for pools that drain
			bool map(GLuint& buffer, u8*& mapped, u32 bytes, bool read = false);
			bool fillOwn(SHandle& buffer, u64 drawnAt, const void* data, u32 bytes);
			void retire(SHandle& buffer);

			COGLES3Driver* Driver = nullptr;
		};
		using SMeshes = CDriverMeshBuffers<SMeshStore, SHWBufferLink>;

		struct SHWBufferLink_opengl : public SMeshes::SLink
		{
			SHWBufferLink_opengl(const scene::IMeshBuffer *meshBuffer)
			: SMeshes::SLink(meshBuffer), vbo_verticesID(0), vbo_indicesID(0)
			, vbo_verticesSize(0), vbo_indicesSize(0)
			{}

			u32 vbo_verticesID; //tmp
			u32 vbo_indicesID; //tmp

			u32 vbo_verticesSize; //tmp
			u32 vbo_indicesSize; //tmp

			//! A static triangle list that goes into the shared pools
			bool Pooled = false;
		};

		bool updateVertexHardwareBuffer(SHWBufferLink_opengl *HWBuffer);
		bool updateIndexHardwareBuffer(SHWBufferLink_opengl *HWBuffer);

		//! updates hardware buffer if needed
		virtual bool updateHardwareBuffer(SHWBufferLink *HWBuffer) IRR_OVERRIDE;

		//! Create hardware buffer from mesh
		virtual SHWBufferLink *createHardwareBuffer(const scene::IMeshBuffer* mb) IRR_OVERRIDE;

		//! Delete hardware buffer (only some drivers can)
		virtual void deleteHardwareBuffer(SHWBufferLink *HWBuffer) IRR_OVERRIDE;

		//! Draw hardware buffer
		virtual void drawHardwareBuffer(SHWBufferLink *HWBuffer) IRR_OVERRIDE;

		//! Static triangle lists go into the pools at any size
		virtual bool isHardwareBufferRecommend(const scene::IMeshBuffer* mb) IRR_OVERRIDE;

		//! Sets the material once and binds buffers only when they change
		virtual void drawMeshBuffers(const scene::IMeshBuffer* const* buffers,
				u32 count) IRR_OVERRIDE;

		virtual IRenderTarget* addRenderTarget() IRR_OVERRIDE;

		//! queries the features of the driver, returns true if feature is available
		virtual bool queryFeature(E_VIDEO_DRIVER_FEATURE feature) const IRR_OVERRIDE
		{
			return FeatureEnabled[feature] && COGLES3ExtensionHandler::queryFeature(feature);
		}

		// internally used
		virtual void draw2DImageQuad(const video::ITexture* texture, u32 layer, bool flip);

		//! Draws a pixel
//			virtual void drawPixel(u32 x, u32 y, const SColor & color);

		//! Returns the maximum texture size supported.
		virtual core::dimension2du getMaxTextureSize() const IRR_OVERRIDE;

		void OnBackground() IRR_OVERRIDE { WasAway = true; }

		void OnDeviceReset() IRR_OVERRIDE { loseContext("SDL_EVENT_RENDER_DEVICE_RESET"); }

		bool checkDriverReset() IRR_OVERRIDE { return Lost; }

		//! Returns type of video driver
		virtual E_DRIVER_TYPE getDriverType() const IRR_OVERRIDE;

		//! Can be called by an IMaterialRenderer to make its work easier.
		void setBasicRenderStates(const SMaterial& material);

		//! Filters and wrapping are kept in the textures, so every draw checks them
		void setTextureRenderStates(const SMaterial& material);

		//! Adds a new material renderer to the VideoDriver
		virtual s32 addHighLevelShaderMaterial(
				const c8* vertexShaderProgram,
				const c8* vertexShaderEntryPointName = nullptr,
				E_VERTEX_SHADER_TYPE vsCompileTarget = EVST_VS_1_1,
				const c8* pixelShaderProgram = nullptr,
				const c8* pixelShaderEntryPointName = nullptr,
				E_PIXEL_SHADER_TYPE psCompileTarget = EPST_PS_1_1,
				const c8* geometryShaderProgram = nullptr,
				const c8* geometryShaderEntryPointName = "main",
				E_GEOMETRY_SHADER_TYPE gsCompileTarget = EGST_GS_4_0,
				scene::E_PRIMITIVE_TYPE inType = scene::EPT_TRIANGLES,
				scene::E_PRIMITIVE_TYPE outType = scene::EPT_TRIANGLE_STRIP,
				u32 verticesOut = 0,
				IShaderConstantSetCallBack* callback = nullptr,
				E_MATERIAL_TYPE baseMaterial = video::EMT_SOLID,
				s32 userData=0) IRR_OVERRIDE;

		//! Returns pointer to the IGPUProgrammingServices interface.
		virtual IGPUProgrammingServices* getGPUProgrammingServices() IRR_OVERRIDE;

		//! Returns the maximum amount of primitives
		virtual u32 getMaximalPrimitiveCount() const IRR_OVERRIDE;

		virtual ITexture* addRenderTargetTexture(const core::dimension2d<u32>& size,
				const io::path& name, const ECOLOR_FORMAT format = ECF_UNKNOWN) IRR_OVERRIDE;

		//! Creates a render target texture for a cubemap
		ITexture* addRenderTargetTextureCubemap(const irr::u32 sideLen,
				const io::path& name, const ECOLOR_FORMAT format) IRR_OVERRIDE;

		virtual bool setRenderTargetEx(IRenderTarget* target, u16 clearFlag, SColor clearColor = SColor(255, 0, 0, 0),
			f32 clearDepth = 1.f, u8 clearStencil = 0) IRR_OVERRIDE;

		virtual void clearBuffers(u16 flag, SColor color = SColor(255, 0, 0, 0), f32 depth = 1.f, u8 stencil = 0) IRR_OVERRIDE;

		//! Returns an image created from the last rendered frame.
		virtual IImage* createScreenShot(video::ECOLOR_FORMAT format=video::ECF_UNKNOWN, video::E_RENDER_TARGET target=video::ERT_FRAME_BUFFER) IRR_OVERRIDE;

		//! checks if an OpenGL error has happened and prints it (+ some internal code which is usually the line number)
		bool testGLError(int code=0);

		//! Returns the graphics card vendor name.
		virtual core::stringc getVendorInfo() IRR_OVERRIDE
		{
			return VendorName;
		}

		virtual void removeTexture(ITexture* texture) IRR_OVERRIDE;

		//! Check if the driver supports creating textures with the given color format
		virtual bool queryTextureFormat(ECOLOR_FORMAT format) const IRR_OVERRIDE;

		//! Blending as CDriverCommon packs it, 0 for none
		void setBlendState(u32 blend);

		virtual bool getColorFormatParameters(ECOLOR_FORMAT format, GLint& internalFormat, GLenum& pixelFormat,
			GLenum& pixelType, void(**converter)(const void*, u32, void*)) const;

		COGLES3CacheHandler* getCacheHandler() const;

	protected:
		//! inits the opengl-es driver
		virtual bool genericDriverInit(const core::dimension2d<u32>& screenSize, bool stencilBuffer);

		//! turns on the attribute arrays a draw needs and off the rest
		void setVertexAttribs(u32 want);

		//! Points the attributes at vertices, or at the bound buffer when 0; with rest given,
		//! vertices hold only positions and rest the other attributes
		void setVertexPointers(const void* vertices, E_VERTEX_TYPE vType,
			const void* rest = nullptr);

		//! Gives a pooled link's chunks back and leaves the pools
		void releasePooled(SHWBufferLink_opengl* link);
		void unbindDraws();
		//! Binds buffers for draws unless bound; vertices of the type from offset, rest as for
		//! setVertexPointers
		void bindVertices(GLuint buffer, u32 offset, E_VERTEX_TYPE type, u32 rest = 0);
		void bindIndices(GLuint buffer);
		//! Copies vertices into the frame's ring and binds them: the first one's index there, -1
		//! when the ring takes none
		s32 stageVertices(const void* vertices, u32 count, E_VERTEX_TYPE type, bool twoD = false);
		//! The uniforms of a built-in type's program, as the Vulkan driver's blocks
		void setFixedUniforms(E_MATERIAL_TYPE type, bool useTexture = true);
		//! The active 2D program reads pixels of the render target, or clip space
		void set2DProjection(bool pixels);

		void drawQuads2D(const ITexture* texture, const S3DVertex* quads, u32 count,
			const core::rect<s32>* clip, bool alpha, bool alphaChannel) IRR_OVERRIDE;

		void applyViewPort(const core::rect<s32>& vp) IRR_OVERRIDE;

		//! CDriverCommon's draw paths go to this driver's own
		void drawLink(SHWBufferLink* link, u32&) IRR_OVERRIDE { drawHardwareBuffer(link); }

		void drawTriangleList(const void* vertices, u32 vertexCount, const void* indexList,
			u32 indexCount, E_VERTEX_TYPE vType, E_INDEX_TYPE iType) IRR_OVERRIDE;
		void drawLines(const S3DVertex* vertices, u32 count, bool triangles) IRR_OVERRIDE;

		//! No prebuilt programs: the game's GLSL is compiled here
		COGLES3MaterialRenderer* newShaderRenderer(u32, IShaderConstantSetCallBack*,
			E_MATERIAL_TYPE, s32) IRR_OVERRIDE { return nullptr; }
		void gameConstantsChanged() IRR_OVERRIDE {}

		virtual ITexture* createDeviceDependentTexture(const io::path& name, IImage* image) IRR_OVERRIDE;

		virtual ITexture* createDeviceDependentTextureCubemap(const io::path& name, const core::array<IImage*>& image) IRR_OVERRIDE;

		ITexture* createDeviceDependentTexture2DArray(const io::path& name,
			const core::array<IImage*>& images) IRR_OVERRIDE;

		//! Map Irrlicht wrap mode to OpenGL enum
		GLint getTextureWrapMode(u8 clamp) const;

		//! sets the needed renderstates
		void setRenderStates3DMode();

		//! sets the needed renderstates
		void setRenderStates2DMode(bool alpha, bool texture, bool alphaChannel);

		void createMaterialRenderers();

		void loadShaderData(const io::path& vertexShaderName, const io::path& fragmentShaderName,
			std::string& vertexShaderData, std::string& fragmentShaderData);

		// Attribute arrays the context has on, so a draw flips only what it must
		u32 EnabledAttribs = 0;

		SMeshes Meshes;
		//! With the shared pools: draws from memory, and the shared quad order on the GPU
		CDriverRing<SMeshStore> Ring;
		GLuint QuadOrderBuffer = 0;
		//! A fence at the end of each ring slot's last frame, waited before its chunks are reused and
		//! to keep two frames at most in flight
		GLsync MeshFences[SMeshStore::Frames] = {};
		//! The built-in types' programs of CDriverCommon's shaders: plain and alpha tested, with
		//! their uniforms in the order of setFixedUniforms
		struct SFixedProgram
		{
			COGLES3MaterialRenderer* Renderer = nullptr;
			s32 Uniforms[10] = {};
			bool Sent = false;
			SDriverUniforms Uniforms3D;
			SDriverFog Fog;
			s32 Textured = 0;
		};
		SFixedProgram FixedPrograms[2];
		//! Buffers mesh draws keep bound between calls, 0 for none, and where and how the attributes
		//! read the first; draws from memory and changes of buffers unbind them first
		GLuint BoundVertices = 0;
		GLuint BoundIndices = 0;
		u32 BoundVertexOffset = 0;
		E_VERTEX_TYPE BoundVertexType = EVT_STANDARD;

		COGLES3CacheHandler* CacheHandler;
		core::stringc VendorName;
		SIrrlichtCreationParameters Params;

		//! bool to make all renderstates reset if set to true.
		bool ResetRenderStates;

private:

		COGLES3Renderer2D* MaterialRenderer2DActive;
		COGLES3Renderer2D* MaterialRenderer2D;

		//! The shared order 2D quads from memory are drawn in
		std::vector<u16> QuadOrder;

		//! enumeration for rendering modes such as 2d and 3d for minimizing the switching of renderStates.
		enum E_RENDER_MODE
		{
			ERM_NONE = 0, // no render state has been set yet.
			ERM_2D, // 2d drawing rendermode
			ERM_3D // 3d rendering mode
		};

		E_RENDER_MODE CurrentRenderMode;
		irr::io::path OGLES2ShaderPath;

		//! States of the last 3D material, packed, and the polygon offset in the context
		u64 LastStates = 0;
		f32 LastTypeParam = 0.f;
		f32 PolygonOffset = 0.f;

#ifdef _IRR_COMPILE_WITH_SDL_DEVICE_
		CIrrDeviceSDL *SDLDevice;
#endif
#if defined(_IRR_COMPILE_WITH_SDL_DEVICE_) && defined(_IRR_ANDROID_PLATFORM_)
		//! beginScene declined the frame in the background; its endScene shows nothing
		bool FrameDeclined = false;
#endif

		[[gnu::noinline]] void logGLError(GLenum error);
		void logGLErrors();
		void checkAllocated(const c8* what, u64 bytes);
		void noteAllocated(const c8* what, u64 bytes) { Allocated = what; AllocatedBytes = bytes; }
		void loseContext(const c8* at);
		std::string lossReport() const;
		//! The last GL error read, the allocation being checked, which an out of memory is put down
		//! to, and whether one was said
		GLenum LastGLError = GL_NO_ERROR;
		const c8* Allocated = nullptr;
		u64 AllocatedBytes = 0;
		bool OutOfMemory = false;

		IContextManager* ContextManager;
	};

} // end namespace video
} // end namespace irr

#endif // _IRR_COMPILE_WITH_OGLES2_

#endif // IRR_C_OGLES3_DRIVER_H_INCLUDED
