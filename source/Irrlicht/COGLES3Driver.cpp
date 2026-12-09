// Copyright (C) 2026 Maksym H.
// Copyright (C) 2014-2015 Patryk Nadrowski
// Copyright (C) 2009-2010 Amundis
// 2017 modified by Michael Zeilfelder (unifying extension handlers)
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in Irrlicht.h

#include "COGLES3Driver.h"
#include "CNullDriver.h"
#include "IContextManager.h"

#ifdef _IRR_COMPILE_WITH_OGLES2_

#include "COpenGLCoreTexture.h"
#include "COpenGLCoreRenderTarget.h"
#include "COpenGLCoreCacheHandler.h"

#include "EVertexAttributes.h"
#include "CImage.h"
#include "os.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>

#ifdef _IRR_COMPILE_WITH_SDL_DEVICE_
#include "CIrrDeviceSDL.h"
#endif

#ifdef _IRR_COMPILE_WITH_ANDROID_DEVICE_
#include "android_native_app_glue.h"
#endif

#if defined(__ANDROID__) && defined(_IRR_COMPILE_WITH_SDL_DEVICE_)
template <class T> static void loadGL(T& to, const char* name)
{
	to = (T)SDL_GL_GetProcAddress(name);
}
#endif

namespace irr
{
namespace video
{

//! An active uniform of a linked program
struct SOGLES3Uniform
{
	std::string Name;
	GLenum Type = 0;
	GLint Location = -1;
	bool Texture = false;
	//! Always -1: both stages read the one uniform of a name
	s32 Next = -1;
};

//! GLES builds its own programs
struct SOGLES3Program : SDriverProgram
{
	GLuint Object = 0;
	std::vector<SOGLES3Uniform> Uniforms;
};

class COGLES3MaterialRenderer : public CDriverShaderRenderer<COGLES3Driver, SOGLES3Program>
{
public:

	COGLES3MaterialRenderer(
		COGLES3Driver* driver,
		s32& outMaterialTypeNr,
		const c8* vertexShaderProgram = nullptr,
		const c8* pixelShaderProgram = nullptr,
		IShaderConstantSetCallBack* callback = nullptr,
		E_MATERIAL_TYPE baseMaterial = EMT_SOLID,
		s32 userData = 0,
		bool addMaterial = true);

	virtual ~COGLES3MaterialRenderer() IRR_OVERRIDE;

	virtual void OnSetMaterial(const SMaterial& material, const SMaterial& lastMaterial,
		bool resetAllRenderstates, IMaterialRendererServices* services) IRR_OVERRIDE;

	virtual bool OnRender(IMaterialRendererServices* service, E_VERTEX_TYPE vtxtype) IRR_OVERRIDE;

	virtual void startUseProgram() IRR_OVERRIDE;

	using CDriverShaderRenderer::setVertexShaderConstant;
	using CDriverShaderRenderer::setPixelShaderConstant;

	bool setVertexShaderConstant(s32 index, const s32* ints, int count) IRR_OVERRIDE
	{ return setInts(index, ints, count); }

	bool setPixelShaderConstant(s32 index, const s32* ints, int count) IRR_OVERRIDE
	{ return setInts(index, ints, count); }

	bool setVertexShaderConstant(s32, const u32*, int) IRR_OVERRIDE { return false; }

	bool setPixelShaderConstant(s32, const u32*, int) IRR_OVERRIDE { return false; }

protected:

	COGLES3MaterialRenderer(COGLES3Driver* driver,
					IShaderConstantSetCallBack* callback = nullptr,
					E_MATERIAL_TYPE baseMaterial = EMT_SOLID,
					s32 userData = 0);

	void init(s32& outMaterialTypeNr, const c8* vertexShaderProgram,
		const c8* pixelShaderProgram, bool addMaterial = true);

	bool createShader(GLenum shaderType, const char* shader);
	bool linkProgram();

	bool writeConstant(u32 index, const f32* floats, u32 count) IRR_OVERRIDE;
	//! Integers by the uniform's type: a sampler takes the texture layer it reads
	bool setInts(s32 index, const s32* ints, int count);
	//! The program keeps each sampler's unit, so the layers go again only when one moved
	void sendLayers();

	//! The reference an alpha channel base's program last read
	s32 AlphaRefID;
	f32 AlphaRef;
	//! The y scale of clip space the program last read; GL starts it at 0
	s32 FlipYID = -1;
	f32 FlipY = 0.f;
};


COGLES3MaterialRenderer::COGLES3MaterialRenderer(COGLES3Driver* driver,
		s32& outMaterialTypeNr,
		const c8* vertexShaderProgram,
		const c8* pixelShaderProgram,
		IShaderConstantSetCallBack* callback,
		E_MATERIAL_TYPE baseMaterial,
		s32 userData,
		bool addMaterial)
	: CDriverShaderRenderer(driver, new SOGLES3Program, callback, baseMaterial, userData),
	AlphaRefID(-1), AlphaRef(0.f)
{
#ifdef _DEBUG
	setDebugName("COGLES3MaterialRenderer");
#endif

	init(outMaterialTypeNr, vertexShaderProgram, pixelShaderProgram, addMaterial);
}


COGLES3MaterialRenderer::COGLES3MaterialRenderer(COGLES3Driver* driver,
					IShaderConstantSetCallBack* callback,
					E_MATERIAL_TYPE baseMaterial, s32 userData)
: CDriverShaderRenderer(driver, new SOGLES3Program, callback, baseMaterial, userData),
	AlphaRefID(-1), AlphaRef(0.f)
{
}


COGLES3MaterialRenderer::~COGLES3MaterialRenderer()
{
	if (Program->Object)
	{
		GLuint shaders[8];
		GLint count;
		glGetAttachedShaders(Program->Object, 8, &count, shaders);

		count=core::min_(count,8);
		for (GLint i=0; i<count; ++i)
			glDeleteShader(shaders[i]);
		glDeleteProgram(Program->Object);
	}

	delete Program;
}

void COGLES3MaterialRenderer::init(s32& outMaterialTypeNr,
		const c8* vertexShaderProgram,
		const c8* pixelShaderProgram,
		bool addMaterial)
{
	outMaterialTypeNr = -1;

	Program->Object = glCreateProgram();

	if (!Program->Object)
		return;

	if (vertexShaderProgram)
		if (!createShader(GL_VERTEX_SHADER, vertexShaderProgram))
			return;

	if (pixelShaderProgram)
		if (!createShader(GL_FRAGMENT_SHADER, pixelShaderProgram))
			return;

	for ( u32 i = 0; i < EVA_COUNT; ++i )
			glBindAttribLocation( Program->Object, i, sBuiltInVertexAttributeNames[i]);

	if (!linkProgram())
		return;

	settleLayers();
	FlipYID = getVertexShaderConstantID("irrFlipY");

	// A program that tests the alpha channel itself names the reference alphaRef
	if (BaseMaterial == EMT_TRANSPARENT_ALPHA_CHANNEL)
		AlphaRefID = getPixelShaderConstantID("alphaRef");

	if (addMaterial)
		outMaterialTypeNr = Driver->addMaterialRenderer(this);
}


bool COGLES3MaterialRenderer::OnRender(IMaterialRendererServices* service, E_VERTEX_TYPE vtxtype)
{
	if (CallBack && Program->Object)
		CallBack->OnSetConstants(this, UserData);

	return true;
}


void COGLES3MaterialRenderer::OnSetMaterial(const video::SMaterial& material,
				const video::SMaterial& lastMaterial,
				bool resetAllRenderstates,
				video::IMaterialRendererServices* services)
{
	startUseProgram();

	Driver->setBasicRenderStates(material, lastMaterial, resetAllRenderstates);
	//! The built-in types share 2 programs, so their blend comes from the type
	Driver->setBlendState(driverBlend(material.MaterialType <= EMT_ONETEXTURE_BLEND ?
		material.MaterialType : BaseMaterial, material, !Driver->getCurrentRenderTarget()));

	// ES has no alpha test, so the program cuts at the reference of the material
	if (AlphaRefID >= 0 && !core::equals(material.MaterialTypeParam, AlphaRef))
	{
		AlphaRef = material.MaterialTypeParam;
		setPixelShaderConstant(AlphaRefID, &AlphaRef, 1);
	}

	CDriverShaderRenderer::OnSetMaterial(material, lastMaterial, resetAllRenderstates, services);
}


bool COGLES3MaterialRenderer::createShader(GLenum shaderType, const char* shader)
{
	if (Program->Object)
	{
		GLuint shaderHandle = glCreateShader(shaderType);
		glShaderSource(shaderHandle, 1, &shader, nullptr);
		glCompileShader(shaderHandle);

		GLint status = 0;

		glGetShaderiv(shaderHandle, GL_COMPILE_STATUS, &status);

		if (status != GL_TRUE)
		{
			os::Printer::log("GLSL shader failed to compile", ELL_ERROR);

			GLint maxLength=0;
			GLint length;

			glGetShaderiv(shaderHandle, GL_INFO_LOG_LENGTH,
					&maxLength);

			if (maxLength)
			{
				std::vector<GLchar> infoLog(maxLength);
				glGetShaderInfoLog(shaderHandle, maxLength, &length, infoLog.data());
				os::Printer::log(infoLog.data(), ELL_ERROR);
			}

			// nothing holds a shader that was never attached
			glDeleteShader(shaderHandle);
			return false;
		}

		glAttachShader(Program->Object, shaderHandle);
	}

	return true;
}


bool COGLES3MaterialRenderer::linkProgram()
{
	if (Program->Object)
	{
		glLinkProgram(Program->Object);

		GLint status = 0;

		glGetProgramiv(Program->Object, GL_LINK_STATUS, &status);

		if (!status)
		{
			os::Printer::log("GLSL shader program failed to link", ELL_ERROR);

			GLint maxLength=0;
			GLsizei length;

			glGetProgramiv(Program->Object, GL_INFO_LOG_LENGTH, &maxLength);

			if (maxLength)
			{
				std::vector<GLchar> infoLog(maxLength);
				glGetProgramInfoLog(Program->Object, maxLength, &length, infoLog.data());
				os::Printer::log(infoLog.data(), ELL_ERROR);
			}

			return false;
		}

		GLint num = 0;

		glGetProgramiv(Program->Object, GL_ACTIVE_UNIFORMS, &num);

		if (num == 0)
			return true;

		GLint maxlen = -1;

		glGetProgramiv(Program->Object, GL_ACTIVE_UNIFORM_MAX_LENGTH, &maxlen);

		if (maxlen == -1)
		{
			os::Printer::log("GLSL: failed to retrieve uniform information", ELL_ERROR);
			return false;
		}

		if (maxlen == 0)
		{
			os::Printer::log("GLSL: there are active uniforms but max. name length is zero",
				ELL_WARNING);
			Program->Uniforms.clear();
			return true;
		}

		// seems that some implementations use an extra null terminator.
		++maxlen;
		std::vector<c8> buf(maxlen);

		Program->Uniforms.clear();
		Program->Uniforms.reserve(num);

		for (GLint i=0; i < num; ++i)
		{
			SOGLES3Uniform ui;
			std::fill(buf.begin(), buf.end(), 0);

			GLint size;
			glGetActiveUniform(Program->Object, i, maxlen, nullptr, &size, &ui.Type, buf.data());

			// array support, workaround for some bugged drivers.
			ui.Name = std::string(buf.data(), strcspn(buf.data(), "["));
			ui.Location = glGetUniformLocation(Program->Object, buf.data());
			ui.Texture = ui.Type == GL_SAMPLER_2D || ui.Type == GL_SAMPLER_CUBE ||
				ui.Type == GL_SAMPLER_2D_ARRAY;

			Program->Uniforms.push_back(ui);
		}
	}

	return true;
}

void COGLES3MaterialRenderer::startUseProgram()
{
	Driver->getCacheHandler()->setProgram(Program->Object);
	sendLayers();
	//! A texture target is drawn upside down, so its rows lie top down as on Metal and Vulkan
	const f32 flipY = Driver->getCurrentRenderTarget() ? -1.f : 1.f;
	if (FlipYID >= 0 && flipY != FlipY)
	{
		setVertexShaderConstant(FlipYID, &flipY, 1);
		FlipY = flipY;
	}
}

void COGLES3MaterialRenderer::sendLayers()
{
	if (!LayersMoved)
		return;

	for (u32 i = 0; i < Program->Uniforms.size(); ++i)
		if (Program->Uniforms[i].Texture)
			glUniform1i(Program->Uniforms[i].Location, Layers[i]);
	LayersMoved = false;
}

bool COGLES3MaterialRenderer::writeConstant(u32 index, const f32* floats, u32 count)
{
	const SOGLES3Uniform& u = Program->Uniforms[index];
	if (u.Location < 0)
		return false;

	if (u.Texture)
	{
		const s32 layer = (s32)*floats;
		return setInts((s32)index, &layer, 1);
	}

	switch (u.Type)
	{
		case GL_FLOAT:
			glUniform1fv(u.Location, count, floats);
			break;
		case GL_FLOAT_VEC2:
			glUniform2fv(u.Location, count/2, floats);
			break;
		case GL_FLOAT_VEC3:
			glUniform3fv(u.Location, count/3, floats);
			break;
		case GL_FLOAT_VEC4:
			glUniform4fv(u.Location, count/4, floats);
			break;
		case GL_FLOAT_MAT2:
			glUniformMatrix2fv(u.Location, count/4, false, floats);
			break;
		case GL_FLOAT_MAT3:
			glUniformMatrix3fv(u.Location, count/9, false, floats);
			break;
		case GL_FLOAT_MAT4:
			glUniformMatrix4fv(u.Location, count/16, false, floats);
			break;
		default:
			return false;
	}

	return true;
}

bool COGLES3MaterialRenderer::setInts(s32 index, const s32* ints, int count)
{
	if (index < 0 || index >= (s32)Program->Uniforms.size() || !ints || count <= 0)
		return false;

	const SOGLES3Uniform& u = Program->Uniforms[(u32)index];
	if (u.Location < 0)
		return false;

	if (u.Texture)
	{
		const bool set = setTexture(index, ints, count);
		sendLayers();
		return set;
	}

	switch (u.Type)
	{
		case GL_INT:
		case GL_BOOL:
			glUniform1iv(u.Location, count, ints);
			break;
		case GL_INT_VEC2:
		case GL_BOOL_VEC2:
			glUniform2iv(u.Location, count/2, ints);
			break;
		case GL_INT_VEC3:
		case GL_BOOL_VEC3:
			glUniform3iv(u.Location, count/3, ints);
			break;
		case GL_INT_VEC4:
		case GL_BOOL_VEC4:
			glUniform4iv(u.Location, count/4, ints);
			break;
		default:
			return false;
	}

	return true;
}


class COGLES3Renderer2D : public COGLES3MaterialRenderer
{
public:
	COGLES3Renderer2D(const c8* vertexShaderProgram, const c8* pixelShaderProgram,
		COGLES3Driver* driver);
	~COGLES3Renderer2D() IRR_OVERRIDE;

	virtual void OnSetMaterial(const SMaterial& material, const SMaterial& lastMaterial,
		bool resetAllRenderstates, IMaterialRendererServices* services) IRR_OVERRIDE;

	virtual bool OnRender(IMaterialRendererServices* service, E_VERTEX_TYPE vtxtype) IRR_OVERRIDE;

	//! Scale and offset from the positions given to clip space, with the program in use
	void setProjection(const core::matrix4& projection);
	//! With a texture or without; alpha from the vertex times the texture (0) or from the vertex
	//! alone (2), as CDriverCommon
	void setTextureUsage(bool texture, s32 alphaSource);

protected:
	s32 TextureUsageID;
	s32 ProjectionID;
	s32 AlphaSourceID;

	// Uniforms live in the program object, so the last value stays valid
	std::optional<core::matrix4> LastProjection;
	s32 LastTextureUsage = 0;
	s32 LastAlphaSource = 0;
};


COGLES3Renderer2D::COGLES3Renderer2D(const c8* vertexShaderProgram, const c8* pixelShaderProgram,
	COGLES3Driver* driver) :
	COGLES3MaterialRenderer(driver, nullptr, EMT_SOLID)
{
#ifdef _DEBUG
	setDebugName("COGLES3Renderer2D");
#endif

	int Temp = 0;

	init(Temp, vertexShaderProgram, pixelShaderProgram, false);

	startUseProgram();

	// The common shaders untested and without fog
	ProjectionID = getVertexShaderConstantID("uniforms.worldViewProj");
	TextureUsageID = getPixelShaderConstantID("useTexture");
	AlphaSourceID = getPixelShaderConstantID("alphaSource");
	const s32 zero = 0;
	setPixelShaderConstant(getPixelShaderConstantID("tex"), &zero, 1);
	setPixelShaderConstant(TextureUsageID, &zero, 1);
	setPixelShaderConstant(AlphaSourceID, &zero, 1);

	Driver->getCacheHandler()->setProgram(0);
}

COGLES3Renderer2D::~COGLES3Renderer2D()
{
}

void COGLES3Renderer2D::OnSetMaterial(const video::SMaterial& material,
				const video::SMaterial& lastMaterial,
				bool resetAllRenderstates,
				video::IMaterialRendererServices* services)
{
	startUseProgram();
	Driver->setBasicRenderStates(material, lastMaterial, resetAllRenderstates);
}

bool COGLES3Renderer2D::OnRender(IMaterialRendererServices* service, E_VERTEX_TYPE vtxtype)
{
	return true;
}

void COGLES3Renderer2D::setProjection(const core::matrix4& projection)
{
	if (LastProjection && *LastProjection == projection)
		return;
	setVertexShaderConstant(ProjectionID, projection.pointer(), 16);
	LastProjection = projection;
}

void COGLES3Renderer2D::setTextureUsage(bool texture, s32 alphaSource)
{
	const s32 usage = texture ? 1 : 0;
	if (usage != LastTextureUsage)
	{
		setPixelShaderConstant(TextureUsageID, &usage, 1);
		LastTextureUsage = usage;
	}
	if (alphaSource != LastAlphaSource)
	{
		setPixelShaderConstant(AlphaSourceID, &alphaSource, 1);
		LastAlphaSource = alphaSource;
	}
}


	void COGLES3ExtensionHandler::initExtensions()
	{
		getGLVersion();

		getGLExtensions();

		GLint val=0;
		glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &val);
		Feature.MaxTextureUnits = static_cast<u8>(val);

	#ifdef GL_EXT_texture_filter_anisotropic
		if (FeatureAvailable[IRR_GL_EXT_texture_filter_anisotropic])
		{
			glGetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &val);
			MaxAnisotropy = static_cast<u8>(val);
		}
	#endif
		glGetIntegerv(GL_MAX_TEXTURE_SIZE, &val);
		MaxTextureSize=static_cast<u32>(val);

		Feature.MaxTextureUnits = core::min_(Feature.MaxTextureUnits,
			static_cast<u8>(MATERIAL_MAX_TEXTURES));
		Feature.MaxTextureUnits = core::min_(Feature.MaxTextureUnits,
			static_cast<u8>(MATERIAL_MAX_TEXTURES_USED));
		Feature.ColorAttachment = 1;

#if defined(__ANDROID__) && defined(_IRR_COMPILE_WITH_SDL_DEVICE_)
		loadGL(pGlTexImage3D, "glTexImage3D");
		loadGL(pGlTexSubImage3D, "glTexSubImage3D");
		glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &val);
		MaxArrayLayers = val > 0 ? (u32)val : 0;
		TextureArrays = pGlTexImage3D && pGlTexSubImage3D && MaxArrayLayers;
		if (FeatureAvailable[IRR_GL_OES_texture_view] || FeatureAvailable[IRR_GL_EXT_texture_view])
		{
			loadGL(pGlTexStorage3D, "glTexStorage3D");
			loadGL(pGlTextureView, FeatureAvailable[IRR_GL_OES_texture_view] ?
				"glTextureViewOES" : "glTextureViewEXT");
		}
		TextureViews = TextureArrays && pGlTexStorage3D && pGlTextureView;
		const SDriverGpuTraits gpu = driverGpuTraits((const char*)glGetString(GL_RENDERER));
		//! Batches everywhere; pools not on Mali-T and Adreno 3xx
		MeshBatches = true;
		SlowAlphaTestArrays = gpu.SlowAlphaTestArrays;
		//! Adreno clears depth without the stencil by filling the screen
		GmemBins = gpu.Adreno;
		loadGL(pGlInvalidateFramebuffer, "glInvalidateFramebuffer");
		loadGL(pGlDrawRangeElements, "glDrawRangeElements");
		if (FeatureAvailable[IRR_GL_EXT_buffer_storage])
		{
			loadGL(pGlBufferStorage, "glBufferStorageEXT");
			loadGL(pGlMapBufferRange, "glMapBufferRange");
		}
		const char* baseVertex = Version >= 320 ? "glDrawRangeElementsBaseVertex" :
			FeatureAvailable[IRR_GL_EXT_draw_elements_base_vertex] ?
			"glDrawRangeElementsBaseVertexEXT" :
			FeatureAvailable[IRR_GL_OES_draw_elements_base_vertex] ?
			"glDrawRangeElementsBaseVertexOES" : nullptr;
		if (baseVertex)
			loadGL(pGlDrawRangeElementsBaseVertex, baseVertex);
		loadGL(pGlFenceSync, "glFenceSync");
		loadGL(pGlClientWaitSync, "glClientWaitSync");
		loadGL(pGlDeleteSync, "glDeleteSync");
		SharedPools = gpu.MeshBatches && pGlBufferStorage && pGlMapBufferRange &&
			pGlDrawRangeElementsBaseVertex && pGlFenceSync && pGlClientWaitSync && pGlDeleteSync;
		SplitPositions = SharedPools && gpu.SplitPositions;
#endif
		os::Printer::log("GLES2 texture arrays, layers", std::to_string(MaxArrayLayers).c_str(),
			ELL_INFORMATION);
		os::Printer::log("GLES2 shared pools", SharedPools ? "yes" : "no", ELL_INFORMATION);
		os::Printer::log("GLES2 texture views", TextureViews ? "yes" : "no", ELL_INFORMATION);
		os::Printer::log("GLES2 split positions", SplitPositions ? "yes" : "no", ELL_INFORMATION);
	}

#ifdef _IRR_COMPILE_WITH_SDL_DEVICE_
COGLES3Driver::COGLES3Driver(const SIrrlichtCreationParameters& params, io::IFileSystem* io,
		CIrrDeviceSDL* device, IContextManager* contextManager)
	: CDriverCommon(io, params.WindowSize), COGLES3ExtensionHandler(), CacheHandler(nullptr),
	Params(params), ResetRenderStates(true),
	MaterialRenderer2DActive(nullptr), MaterialRenderer2D(nullptr),
	CurrentRenderMode(ERM_NONE),
	OGLES2ShaderPath(params.OGLES2ShaderPath),
	SDLDevice(device), ContextManager(contextManager)
{
	Meshes.Store.Driver = this;
	Ring.Store = &Meshes.Store;
#ifdef _DEBUG
	setDebugName("COGLES3Driver");
#endif

	if (ContextManager)
	{
		// ANGLE path: the device already initialized the manager against the
		// window's layer, so only the surface and context are left to create.
		ContextManager->grab();
		ContextManager->generateSurface();
		ContextManager->generateContext();
		ContextManager->activateContext(ContextManager->getContext(), false);
	}

	// Exposed even under ANGLE: nothing here reads the EGL data back, while
	// callers need the window to drive text input.
	ExposedData.OpenGLSDL.Window = device->getWindow();
	ExposedData.OpenGLSDL.Context = device->getContext();
}

#endif

COGLES3Driver::~COGLES3Driver()
{
	ExposedData.OpenGLSDL.Window = nullptr;
	ExposedData.OpenGLSDL.Context = nullptr;

	deleteMaterialRenders();

	CacheHandler->getTextureCache().clear();

	removeAllRenderTargets();
	deleteAllTextures();
	removeAllOcclusionQueries();
	removeEveryHardwareBuffer();
	for (GLsync& fence : MeshFences)
		if (fence)
			pGlDeleteSync(fence);
	Meshes.Store.drop(true);
	Ring.clear();
	glDeleteBuffers(1, &QuadOrderBuffer);

	delete MaterialRenderer2D;
	for (SFixedProgram& program : FixedPrograms)
		if (program.Renderer)
			program.Renderer->drop();
	delete CacheHandler;

	if (ContextManager)
	{
		ContextManager->destroyContext();
		ContextManager->destroySurface();
		ContextManager->terminate();
		ContextManager->drop();
	}
}

	bool COGLES3Driver::genericDriverInit(const core::dimension2d<u32>& screenSize,
		bool stencilBuffer)
	{
		const c8* version = (const c8*)glGetString(GL_VERSION);
		if (version)
			Name.assign(version, version + strlen(version));
		printVersion();

		// print renderer information
		const GLubyte* vendor = glGetString(GL_VENDOR);
		if (vendor)
			VendorName = (const char*)vendor;
		os::Printer::log(VendorName.c_str(), ELL_INFORMATION);

		const GLubyte* renderer = glGetString(GL_RENDERER);
		std::string rendererName = renderer ? (const char*)renderer : "";
		os::Printer::log("GLES2 renderer", rendererName.c_str(), ELL_INFORMATION);

#if defined(_IRR_COMPILE_WITH_ANGLE_)
		// Catch a silent fallback to the system GL driver.
		if (Params.DriverType == EDT_ANGLE)
		{
			if (rendererName.find("ANGLE") == std::string::npos)
				os::Printer::log("EDT_ANGLE was requested but the context is not backed "
					"by ANGLE.", ELL_WARNING);
			else if (rendererName.find("OpenGL") != std::string::npos)
				os::Printer::log("ANGLE renders through its OpenGL backend.", ELL_WARNING);
		}
#endif

		// load extensions
		initExtensions();
		Meshes.SplitPositions = SplitPositions;
		//! As on Vulkan and Metal: indices of quads and of changing meshes are not kept
		if (SharedPools)
		{
			std::vector<u16> order(DRIVER_QUAD_ORDER_QUADS * 6);
			fillQuadOrder(order.data());
			glGenBuffers(1, &QuadOrderBuffer);
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, QuadOrderBuffer);
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, order.size() * 2, order.data(), GL_STATIC_DRAW);
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
			Meshes.QuadOrder = QuadOrderBuffer != 0;
		}
		//! Unused meshes keep their buffers 1000 frames, as on OpenGL
		HWBufferIdleFrames = 1000;

		// A fresh context has every attribute array off, which is what the mask starts at
		EnabledAttribs = 0;

		// reset cache handler
		delete CacheHandler;
		CacheHandler = new COGLES3CacheHandler(this);

#if defined(_IRR_COMPILE_WITH_SDL_DEVICE_) && defined(_IRR_IOS_PLATFORM_)
		// SDL's UIKit GL path renders into its own FBO; the ANGLE path draws
		// into the EGL surface's default framebuffer instead.
		if (!ContextManager)
		{
			GLuint framebuffer = (GLuint)SDL_GetNumberProperty(
					SDL_GetWindowProperties(SDLDevice->getWindow()),
					SDL_PROP_WINDOW_UIKIT_OPENGL_FRAMEBUFFER_NUMBER, 0);
			CacheHandler->setFBO(framebuffer);
		}
#endif

		StencilBuffer = stencilBuffer;

		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

		for (s32 i = 0; i < ETS_COUNT; ++i)
			setTransform(static_cast<E_TRANSFORMATION_STATE>(i), core::IdentityMatrix);

		setAmbientLight(SColorf(0.0f, 0.0f, 0.0f, 0.0f));
		glClearDepthf(1.0f);

		glHint(GL_GENERATE_MIPMAP_HINT, GL_NICEST);
		glFrontFace(GL_CW);

		// create material renderers
		createMaterialRenderers();

		// set the renderstates
		setRenderStates3DMode();

		// set fog mode
		setFog(FogColor, FogType, FogStart, FogEnd, FogDensity, PixelFog, RangeFog);

		// We need to reset once more at the beginning of the first rendering.
		// This fixes problems with intermediate changes to the material during texture load.
		ResetRenderStates = true;

		testGLError(__LINE__);

		return true;
	}

	void COGLES3Driver::loadShaderData(const io::path& vertexShaderName,
		const io::path& fragmentShaderName, std::string& vertexShaderData,
		std::string& fragmentShaderData)
	{
		const io::path paths[] = { OGLES2ShaderPath + vertexShaderName,
			OGLES2ShaderPath + fragmentShaderName };
		std::string* sources[] = { &vertexShaderData, &fragmentShaderData };
		std::vector<c8> bytes;
		for (u32 i = 0; i < 2; ++i)
		{
			if (readWhole(FileSystem, paths[i], bytes))
				sources[i]->assign(bytes.begin(), bytes.end());
			else
			{
				sources[i]->clear();
				os::Printer::log("Could not read the GLES2 shader", paths[i].c_str(), ELL_ERROR);
			}
		}
	}

	void COGLES3Driver::createMaterialRenderers()
	{
		// The shaders of CDriverCommon as GLSL ES 3.00, as on Metal and Vulkan; the alpha test is
		// fixed in each program
		std::string vertexSource, fragmentSource;
		loadShaderData("Common/CDriverCommon.vert", "Common/CDriverCommon.frag", vertexSource,
			fragmentSource);
		auto commonES = [](const std::string& source, bool alphaTest, bool twoD = false) {
			const c8* body = strchr(source.c_str(), '\n');
			return std::string("#version 300 es\n#define IRR_GLES 1\n#define IRR_ALPHA_TEST ") +
				(alphaTest ? "1\n" : "0\n") + (twoD ? "#define IRR_2D 1\n" : "") +
				(body ? body + 1 : "");
		};
		const std::string vertex = commonES(vertexSource, false);
		const std::string fragment = commonES(fragmentSource, false);
		const std::string fragmentTested = commonES(fragmentSource, true);
		const std::string vertex2D = commonES(vertexSource, false, true);
		const std::string fragment2D = commonES(fragmentSource, false, true);

		//! Kept out of MaterialRenderers, where the built-in types have CDriverCommon's renderers
		auto fixed = [&](const std::string& pixel) {
			s32 unused;
			return new COGLES3MaterialRenderer(this, unused, vertex.c_str(), pixel.c_str(), nullptr,
				EMT_SOLID, 0, false);
		};
		FixedPrograms[0].Renderer = fixed(fragment);
		FixedPrograms[1].Renderer = fixed(fragmentTested);

		const c8* const names[10] = { "uniforms.worldViewProj", "uniforms.worldView",
			"fog.color", "fog.scale", "fog.end", "fog.mode", "fog.alphaRef", "useTexture",
			"alphaSource", "tex" };
		for (SFixedProgram& program : FixedPrograms)
			for (u32 u = 0; u < 10; ++u)
				program.Uniforms[u] = program.Renderer->getPixelShaderConstantID(names[u]);

		// 2D draws with the same shaders, untested and without fog, projected by its own matrix
		MaterialRenderer2D = new COGLES3Renderer2D(vertex2D.c_str(), fragment2D.c_str(), this);
	}

	bool COGLES3Driver::beginScene(u16 clearFlag, SColor clearColor, f32 clearDepth,
		u8 clearStencil, const SExposedVideoData& videoData, core::rect<s32>* sourceRect)
	{
		flush2D();
		CNullDriver::beginScene(clearFlag, clearColor, clearDepth, clearStencil, videoData, sourceRect);

#if defined(_IRR_COMPILE_WITH_SDL_DEVICE_) && defined(_IRR_ANDROID_PLATFORM_)
		//! A pause the system sent meanwhile takes the context away; the frame waits for the app to come back
		FrameDeclined = !SDLDevice->waitForForeground();
		if (FrameDeclined)
			return false;
#endif
		startFrame();

		if (ContextManager)
			ContextManager->activateContext(videoData, true);

		//! Two frames at most in flight, as on Vulkan: a slow GPU would queue more
		if (GLsync fence = MeshFences[(FrameCounter + 1) % SMeshStore::Frames])
			pGlClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000);

		//! Chunks given back in this ring slot's last frame are reused once the GPU is past it
		if (SharedPools)
		{
			const u32 ring = FrameCounter % SMeshStore::Frames;
			if (GLsync& fence = MeshFences[ring])
			{
				pGlClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
				pGlDeleteSync(fence);
				fence = nullptr;
			}
			Meshes.advance(ring, FrameCounter, HWBufferList);
			Ring.advance(ring);
		}

		// Copied from OpenGL driver
		glFrontFace(CurrentRenderTarget ? GL_CCW : GL_CW);

		clearBuffers(clearFlag, clearColor, clearDepth, clearStencil);

		return true;
	}

	//! Logs a GL error once per code; the first out of memory names the allocation being checked
	void COGLES3Driver::logGLError(GLenum error)
	{
		LastGLError = error;
		char line[96];
		snprintf(line, sizeof(line), "GLES2 error 0x%04x", error);
		if (error == GL_OUT_OF_MEMORY && Allocated)
		{
			if (OutOfMemory)
				return;
			OutOfMemory = true;
			snprintf(line, sizeof(line), "GLES2 could not allocate %s of %llu KB", Allocated,
					(unsigned long long)((AllocatedBytes + 1023) >> 10));
		}
		os::Printer::logOnce(line, ELL_ERROR);
	}

	//! Logs each GL error once, in release builds as well
	void COGLES3Driver::logGLErrors()
	{
		//! Bounded, in case a driver keeps answering errors
		for (u32 i = 0; i < 8; ++i)
		{
			const GLenum error = glGetError();
			if (error == GL_NO_ERROR)
				break;
			logGLError(error);
		}
		Allocated = nullptr;
	}

	//! Reads the error of memory just asked for at once
	void COGLES3Driver::checkAllocated(const c8* what, u64 bytes)
	{
		noteAllocated(what, bytes);
		if (const GLenum error = glGetError())
			logGLError(error);
		Allocated = nullptr;
	}


	//! Says once that the context was lost, with what the driver held; checkDriverReset tells the
	//! game
	void COGLES3Driver::loseContext(const c8* at)
	{
		driverLoseDevice(*this, "The GLES2 context was lost at", at,
				[this] { return lossReport(); });
	}


	//! What a lost context leaves to tell past driverLossReport: the buffers and textures held and
	//! the last GL error
	std::string COGLES3Driver::lossReport() const
	{
		u64 own = 0;
		for (const SHWBufferLink* each : HWBufferList)
		{
			const SHWBufferLink_opengl* link = static_cast<const SHWBufferLink_opengl*>(each);
			own += link->vbo_verticesSize + link->vbo_indicesSize;
			//! A pooled mesh grown past the largest chunk has buffers of its own
			if (link->Pooled && !link->Shared && link->IndexCount)
				own += link->VertexCount * getVertexPitchFromType(link->VertexType) +
						link->IndexCount * (link->IndexType == EIT_32BIT ? 4 : 2);
		}
		//! Mip levels add a third; array textures count one layer
		u64 textures = 0;
		for (u32 i = 0; i < Textures.size(); ++i)
		{
			const ITexture* texture = Textures[i].Surface;
			textures += (u64)texture->getPitch() * texture->getSize().Height *
					(texture->getType() == ETT_CUBEMAP ? 6 : 1) *
					(texture->hasMipMaps() ? 4 : 3) / 3;
		}
		char error[8] = "none";
		if (LastGLError != GL_NO_ERROR)
			snprintf(error, sizeof(error), "0x%04x", LastGLError);
		char text[192];
		snprintf(text, sizeof(text), "; %u mesh buffers, %u pools of %u MB, %u MB of own buffers; "
				"%u textures of %u MB; last GL error %s", (u32)HWBufferList.size(),
				(u32)Meshes.Pools.size(), (u32)(Meshes.pooledBytes() >> 20), (u32)(own >> 20),
				Textures.size(), (u32)(textures >> 20), error);
		return text;
	}


	bool COGLES3Driver::endScene()
	{
		flush2D();
		// Bindings last a frame, as on Vulkan and Metal: chunks pass to other meshes between frames
		unbindDraws();
		CNullDriver::endScene();

#if defined(_IRR_COMPILE_WITH_SDL_DEVICE_) && defined(_IRR_ANDROID_PLATFORM_)
		//! The game draws a declined frame all the same, with no context to show it in
		if (FrameDeclined)
			return false;
#endif

		//! Tilers would store depth and stencil back to memory at every frame
		if (pGlInvalidateFramebuffer)
		{
			const GLenum attachments[] = { GL_DEPTH, GL_STENCIL };
			pGlInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachments);
		}

		if (pGlFenceSync)
		{
			GLsync& fence = MeshFences[FrameCounter % SMeshStore::Frames];
			if (fence)
				pGlDeleteSync(fence);
			fence = pGlFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		}

#if !defined(_IRR_COMPILE_WITH_ANGLE_)
		// The swap below flushes implicitly, but keep this on native drivers.
		// On ANGLE it costs an extra command buffer commit per frame.
		glFlush();
#endif

		//! Every 120 frames: on some drivers the check waits for their GL thread
		if (FrameCounter % 120 == 0)
			logGLErrors();

		bool status = false;

		if (ContextManager)
			status = ContextManager->swapBuffers();

#ifdef _IRR_COMPILE_WITH_SDL_DEVICE_
		if (!ContextManager)
		{
#ifdef _IRR_IOS_PLATFORM_
			GLuint renderbuffer = (GLuint)SDL_GetNumberProperty(
					SDL_GetWindowProperties(SDLDevice->getWindow()),
					SDL_PROP_WINDOW_UIKIT_OPENGL_RENDERBUFFER_NUMBER, 0);

			glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
#endif

			//! Each reason SDL gives once; EGL_CONTEXT_LOST alone takes the context for good, a
			//! surface gone with the app to the background comes back
			if (!SDL_GL_SwapWindow(SDLDevice->getWindow()))
			{
				os::Printer::logOnce((std::string("GLES2 could not show the frame: ") +
						SDL_GetError()).c_str(), ELL_ERROR);
				if (strstr(SDL_GetError(), "EGL_CONTEXT_LOST"))
					loseContext("SDL_GL_SwapWindow");
			}
			status = true;
		}
#endif

		return status;
	}


	bool COGLES3Driver::updateVertexHardwareBuffer(SHWBufferLink_opengl *HWBuffer)
	{
		if (!HWBuffer)
			return false;

		const scene::IMeshBuffer* mb = HWBuffer->MeshBuffer;
		const void* vertices = mb->getVertices();
		const u32 vertexCount = mb->getVertexCount();
		const E_VERTEX_TYPE vType = mb->getVertexType();
		const u32 vertexSize = getVertexPitchFromType(vType);

		const void *buffer = vertices;
		size_t bufferSize = vertexSize * vertexCount;

		//get or create buffer
		bool newBuffer = false;
		if (!HWBuffer->vbo_verticesID)
		{
			glGenBuffers(1, &HWBuffer->vbo_verticesID);
			if (!HWBuffer->vbo_verticesID) return false;
			newBuffer = true;
		}
		else if (HWBuffer->vbo_verticesSize < bufferSize)
		{
			newBuffer = true;
		}

		glBindBuffer(GL_ARRAY_BUFFER, HWBuffer->vbo_verticesID);

		// copy data to graphics card
		if (!newBuffer)
			glBufferSubData(GL_ARRAY_BUFFER, 0, bufferSize, buffer);
		else
		{
			HWBuffer->vbo_verticesSize = (u32)bufferSize;

			//! Mali Midgard prepares the positions of static buffers on its worker threads, at
			//! a core's worth of time while the world streams in
			glBufferData(GL_ARRAY_BUFFER, bufferSize, buffer, GL_DYNAMIC_DRAW);
		}

		glBindBuffer(GL_ARRAY_BUFFER, 0);

		return (!testGLError(__LINE__));
	}


	bool COGLES3Driver::updateIndexHardwareBuffer(SHWBufferLink_opengl *HWBuffer)
	{
		if (!HWBuffer)
			return false;

		const scene::IMeshBuffer* mb = HWBuffer->MeshBuffer;

		const void* indices = mb->getIndices();
		u32 indexCount = mb->getIndexCount();
		const u32 indexSize = mb->getIndexType() == EIT_32BIT ? 4 : 2;

		//get or create buffer
		bool newBuffer = false;
		if (!HWBuffer->vbo_indicesID)
		{
			glGenBuffers(1, &HWBuffer->vbo_indicesID);
			if (!HWBuffer->vbo_indicesID) return false;
			newBuffer = true;
		}
		else if (HWBuffer->vbo_indicesSize < indexCount*indexSize)
		{
			newBuffer = true;
		}

		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, HWBuffer->vbo_indicesID);

		// copy data to graphics card
		if (!newBuffer)
			glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, indexCount * indexSize, indices);
		else
		{
			HWBuffer->vbo_indicesSize = indexCount * indexSize;

			if (HWBuffer->Mapped_Index == scene::EHM_STATIC)
				glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexCount * indexSize, indices, GL_STATIC_DRAW);
			else
				glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexCount * indexSize, indices, GL_DYNAMIC_DRAW);
		}

		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

		return (!testGLError(__LINE__));
	}


	//! updates hardware buffer if needed
	bool COGLES3Driver::updateHardwareBuffer(SHWBufferLink *HWBuffer)
	{
		if (!HWBuffer)
			return false;

		SHWBufferLink_opengl* link = static_cast<SHWBufferLink_opengl*>(HWBuffer);
		if (link->Pooled)
		{
			//! As on Vulkan and Metal, a mesh that changes is copied again
			if (Meshes.update(link))
				return true;
			//! One the pools cannot take gets buffers of its own
			releasePooled(link);
		}
		//! Buffers of its own that gave their data up never change
		if (link->Pinned)
			return true;

		unbindDraws();
		if (HWBuffer->Mapped_Vertex != scene::EHM_NEVER)
		{
			if (HWBuffer->ChangedID_Vertex != HWBuffer->MeshBuffer->getChangedID_Vertex()
				|| !static_cast<SHWBufferLink_opengl*>(HWBuffer)->vbo_verticesID)
			{

				HWBuffer->ChangedID_Vertex = HWBuffer->MeshBuffer->getChangedID_Vertex();

				if (!updateVertexHardwareBuffer(static_cast<SHWBufferLink_opengl*>(HWBuffer)))
					return false;
			}
		}

		if (HWBuffer->Mapped_Index != scene::EHM_NEVER)
		{
			if (HWBuffer->ChangedID_Index != HWBuffer->MeshBuffer->getChangedID_Index()
				|| !static_cast<SHWBufferLink_opengl*>(HWBuffer)->vbo_indicesID)
			{

				HWBuffer->ChangedID_Index = HWBuffer->MeshBuffer->getChangedID_Index();

				if (!updateIndexHardwareBuffer((SHWBufferLink_opengl*)HWBuffer))
					return false;
			}
		}

		//! As in the pools, a buffer the game never changes keeps its only copy on the GPU
		if (link->Mapped_Vertex == scene::EHM_STATIC && link->Mapped_Index == scene::EHM_STATIC)
			link->Pinned = const_cast<scene::IMeshBuffer*>(link->MeshBuffer)->releaseData();
		return true;
	}


	//! Create hardware buffer from meshbuffer
	COGLES3Driver::SHWBufferLink *COGLES3Driver::createHardwareBuffer(const scene::IMeshBuffer* mb)
	{
		if (!mb || (mb->getHardwareMappingHint_Index() == scene::EHM_NEVER && mb->getHardwareMappingHint_Vertex() == scene::EHM_NEVER))
			return nullptr;

		SHWBufferLink_opengl *HWBuffer = new SHWBufferLink_opengl(mb);

		//add to map
		HWBuffer->listPosition = HWBufferList.insert(HWBufferList.end(), HWBuffer);

		HWBuffer->ChangedID_Vertex = HWBuffer->MeshBuffer->getChangedID_Vertex();
		HWBuffer->ChangedID_Index = HWBuffer->MeshBuffer->getChangedID_Index();
		HWBuffer->Mapped_Vertex = mb->getHardwareMappingHint_Vertex();
		HWBuffer->Mapped_Index = mb->getHardwareMappingHint_Index();
		HWBuffer->LastUsed = 0;
		HWBuffer->vbo_verticesID = 0;
		HWBuffer->vbo_indicesID = 0;
		HWBuffer->vbo_verticesSize = 0;
		HWBuffer->vbo_indicesSize = 0;
		HWBuffer->Shared = HWBuffer->Pooled = SharedPools &&
				HWBuffer->Mapped_Vertex == scene::EHM_STATIC &&
				HWBuffer->Mapped_Index == scene::EHM_STATIC &&
				mb->getPrimitiveType() == scene::EPT_TRIANGLES && mb->getIndexType() == EIT_16BIT;

		if (!updateHardwareBuffer(HWBuffer))
		{
			deleteHardwareBuffer(HWBuffer);
			return nullptr;
		}

		return HWBuffer;
	}


	void COGLES3Driver::deleteHardwareBuffer(SHWBufferLink *link)
	{
		if (!link)
			return;

		SHWBufferLink_opengl *HWBuffer = static_cast<SHWBufferLink_opengl*>(link);
		releasePooled(HWBuffer);
		unbindDraws();
		if (HWBuffer->vbo_verticesID)
		{
			glDeleteBuffers(1, &HWBuffer->vbo_verticesID);
			HWBuffer->vbo_verticesID = 0;
		}
		if (HWBuffer->vbo_indicesID)
		{
			glDeleteBuffers(1, &HWBuffer->vbo_indicesID);
			HWBuffer->vbo_indicesID = 0;
		}

		CNullDriver::deleteHardwareBuffer(link);
	}


	//! Draw hardware buffer
	void COGLES3Driver::drawHardwareBuffer(SHWBufferLink *link)
	{
		flush2D();
		if (!link)
			return;

		SHWBufferLink_opengl *HWBuffer = static_cast<SHWBufferLink_opengl*>(link);

		updateHardwareBuffer(HWBuffer); //check if update is needed

		HWBuffer->LastUsed = 0;//reset count

		const scene::IMeshBuffer* mb = HWBuffer->MeshBuffer;
		if (HWBuffer->Pooled && HWBuffer->IndexCount)
		{
			drawMeshBuffers(&mb, 1);
			return;
		}
		if (!mb->getVertexCount() || !mb->getPrimitiveCount())
			return;
		PrimitivesDrawn += mb->getPrimitiveCount();
		const void *vertices = mb->getVertices();
		const void *indexList = mb->getIndices();
		unbindDraws();

		if (HWBuffer->Mapped_Vertex != scene::EHM_NEVER)
		{
			glBindBuffer(GL_ARRAY_BUFFER, HWBuffer->vbo_verticesID);
			vertices = nullptr;
		}

		if (HWBuffer->Mapped_Index != scene::EHM_NEVER)
		{
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, HWBuffer->vbo_indicesID);
			indexList = nullptr;
		}


		drawTriangleList(vertices, mb->getVertexCount(), indexList, mb->getPrimitiveCount() * 3,
				mb->getVertexType(), mb->getIndexType());

		if (HWBuffer->Mapped_Vertex != scene::EHM_NEVER)
			glBindBuffer(GL_ARRAY_BUFFER, 0);

		if (HWBuffer->Mapped_Index != scene::EHM_NEVER)
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	}


	IRenderTarget* COGLES3Driver::addRenderTarget()
	{
		COGLES3RenderTarget* renderTarget = new COGLES3RenderTarget(this);
		RenderTargets.push_back(renderTarget);

		return renderTarget;
	}


	// small helper function to create vertex buffer object adress offsets
	static inline u8* buffer_offset(const long offset)
	{
		return (u8*)offset;
	}


	// Turns on the attribute arrays a draw needs and off the rest, touching only what differs
	void COGLES3Driver::setVertexAttribs(u32 want)
	{
		const u32 differ = EnabledAttribs ^ want;
		if (!differ)
			return;

		for (u32 i = 0; i < EVA_COUNT; ++i)
		{
			if (!(differ & (1u << i)))
				continue;
			if (want & (1u << i))
				glEnableVertexAttribArray(i);
			else
				glDisableVertexAttribArray(i);
		}

		EnabledAttribs = want;
	}


	void COGLES3Driver::drawTriangleList(const void* vertices, u32 vertexCount,
			const void* indexList, u32 indexCount, E_VERTEX_TYPE vType, E_INDEX_TYPE iType)
	{
		setRenderStates3DMode();

		const GLenum mode = LastMaterial.Wireframe ? GL_LINES :
				LastMaterial.PointCloud ? GL_POINTS : GL_TRIANGLES;
		const GLenum indexSize = iType == EIT_32BIT ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;

		//! Triangles from memory go through the frame's ring, as on Vulkan and Metal
		const s32 base = vertices && indexList ? stageVertices(vertices, vertexCount, vType) : -1;
		const u32 width = iType == EIT_32BIT ? 4 : 2;
		const auto [indices, at] = base >= 0 ?
				Ring.stage(indexList, indexCount * width, width) : std::pair<GLuint, u32>();
		if (indices)
		{
			bindIndices(indices);
			pGlDrawRangeElementsBaseVertex(mode, 0, vertexCount - 1, indexCount, indexSize,
					buffer_offset(at), base);
			return;
		}

		unbindDraws();
		setVertexPointers(vertices, vType);
		//! With the vertices in a bound buffer their range goes along: Mali before Valhall
		//! would scan the indices for it
		if (!vertices && pGlDrawRangeElements)
			pGlDrawRangeElements(mode, 0, vertexCount - 1, indexCount, indexSize, indexList);
		else
			glDrawElements(mode, indexCount, indexSize, indexList);
	}


	void COGLES3Driver::setVertexPointers(const void* vertices, E_VERTEX_TYPE vType,
			const void* rest)
	{
		setVertexAttribs((1u << EVA_POSITION) | (1u << EVA_COLOR) | (1u << EVA_NORMAL) |
				(1u << EVA_TCOORD0) | (vType == EVT_2TCOORDS ? (1u << EVA_TCOORD1) :
				vType == EVT_TANGENTS ? ((1u << EVA_TANGENT) | (1u << EVA_BINORMAL)) : 0u));

		const u8* v = static_cast<const u8*>(vertices);
		GLsizei stride = getVertexPitchFromType(vType);
		glVertexAttribPointer(EVA_POSITION, 3, GL_FLOAT, false, rest ? 12 : stride, v);
		//! The rest holds each vertex without its 12 bytes of position
		if (rest)
		{
			v = static_cast<const u8*>(rest) - 12;
			stride -= 12;
		}
		if (vType == EVT_STANDARD_PACKED)
		{
			glVertexAttribPointer(EVA_NORMAL, 4, GL_BYTE, true, stride, v + 12);
			glVertexAttribPointer(EVA_COLOR, 4, GL_UNSIGNED_BYTE, true, stride, v + 16);
			glVertexAttribPointer(EVA_TCOORD0, 2, GL_FLOAT, false, stride, v + 20);
			return;
		}

		glVertexAttribPointer(EVA_NORMAL, 3, GL_FLOAT, false, stride, v + 12);
		glVertexAttribPointer(EVA_COLOR, 4, GL_UNSIGNED_BYTE, true, stride, v + 24);
		glVertexAttribPointer(EVA_TCOORD0, 2, GL_FLOAT, false, stride, v + 28);
		if (vType == EVT_2TCOORDS)
			glVertexAttribPointer(EVA_TCOORD1, 2, GL_FLOAT, false, stride, v + 36);
		else if (vType == EVT_TANGENTS)
		{
			glVertexAttribPointer(EVA_TANGENT, 3, GL_FLOAT, false, stride, v + 36);
			glVertexAttribPointer(EVA_BINORMAL, 3, GL_FLOAT, false, stride, v + 48);
		}
	}


	bool COGLES3Driver::isHardwareBufferRecommend(const scene::IMeshBuffer* mb)
	{
		if (!mb || mb->getPrimitiveType() != scene::EPT_TRIANGLES)
			return false;
		//! Without pools every static mesh has buffers of its own
		if ((!SharedPools || mb->getIndexType() == EIT_16BIT) &&
				mb->getHardwareMappingHint_Vertex() == scene::EHM_STATIC &&
				mb->getHardwareMappingHint_Index() == scene::EHM_STATIC)
			return true;

		return CNullDriver::isHardwareBufferRecommend(mb);
	}


	bool COGLES3Driver::SMeshStore::map(GLuint& buffer, u8*& mapped, u32 bytes, bool read)
	{
		Driver->unbindDraws();
		glGenBuffers(1, &buffer);
		glBindBuffer(GL_ARRAY_BUFFER, buffer);
		//! Write, persistent and coherent; a page of slack past the end, which Mali may read
		const GLbitfield flags = (read ? 0x0001 : 0) | 0x0002 | 0x0040 | 0x0080;
		mapped = nullptr;
		if (buffer)
		{
			Driver->logGLErrors();
			Driver->pGlBufferStorage(GL_ARRAY_BUFFER, bytes + 4096, nullptr, flags);
			Driver->checkAllocated(read ? "a mesh pool" : "a ring block", bytes + 4096);
			mapped = static_cast<u8*>(Driver->pGlMapBufferRange(GL_ARRAY_BUFFER, 0, bytes, flags));
		}
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		if (!mapped)
			retire(buffer);
		return mapped != nullptr;
	}


	bool COGLES3Driver::SMeshStore::fillOwn(SHandle& buffer, u64, const void* data, u32 bytes)
	{
		if (!buffer)
			glGenBuffers(1, &buffer);
		if (!buffer)
			return false;
		Driver->unbindDraws();
		glBindBuffer(GL_ARRAY_BUFFER, buffer);
		glBufferData(GL_ARRAY_BUFFER, bytes, data, GL_DYNAMIC_DRAW);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		return true;
	}


	void COGLES3Driver::SMeshStore::retire(SHandle& buffer)
	{
		Driver->unbindDraws();
		if (buffer)
			glDeleteBuffers(1, &buffer);
		buffer = 0;
	}


	void COGLES3Driver::releasePooled(SHWBufferLink_opengl* link)
	{
		if (!link->Pooled)
			return;
		Meshes.release(link);
		link->IndexCount = 0;
		link->Pooled = link->Shared = false;
	}


	void COGLES3Driver::set2DProjection(bool pixels)
	{
		if (MaterialRenderer2DActive)
			MaterialRenderer2DActive->setProjection(pixels ? ortho2D() : core::IdentityMatrix);
	}


	//! The program of a built-in type: the 2 alpha channel types test the alpha, the others not
	static u32 fixedProgram(E_MATERIAL_TYPE type)
	{
		return alphaTested(type) ? 1 : 0;
	}


	void COGLES3Driver::setFixedUniforms(E_MATERIAL_TYPE type, bool useTexture)
	{
		SFixedProgram& program = FixedPrograms[fixedProgram(type)];
		const SDriverUniforms uniforms = fixedUniforms();
		const SDriverFog fog = fixedFog(type);
		const s32 mode = (s32)fog.mode;
		const s32 textured = useTexture && Material.getTexture(0) ? 1 : 0;
		const s32 source = (s32)alphaSourceFor(type, textured != 0);
		const s32 unit = 0;

		//! The program keeps what it was sent: the blocks go again only when they changed
		COGLES3MaterialRenderer* r = program.Renderer;
		const s32* id = program.Uniforms;
		if (!program.Sent || memcmp(&uniforms, &program.Uniforms3D, sizeof(uniforms)) != 0)
		{
			r->setPixelShaderConstant(id[0], uniforms.worldViewProj.pointer(), 16);
			r->setPixelShaderConstant(id[1], uniforms.worldView.pointer(), 16);
			program.Uniforms3D = uniforms;
		}
		if (!program.Sent || memcmp(&fog, &program.Fog, sizeof(fog)) != 0 ||
				textured != program.Textured)
		{
			r->setPixelShaderConstant(id[2], fog.color, 4);
			r->setPixelShaderConstant(id[3], &fog.scale, 1);
			r->setPixelShaderConstant(id[4], &fog.end, 1);
			r->setPixelShaderConstant(id[5], &mode, 1);
			r->setPixelShaderConstant(id[6], &fog.alphaRef, 1);
			r->setPixelShaderConstant(id[7], &textured, 1);
			r->setPixelShaderConstant(id[8], &source, 1);
			r->setPixelShaderConstant(id[9], &unit, 1);
			program.Fog = fog;
			program.Textured = textured;
		}
		program.Sent = true;
	}


	void COGLES3Driver::unbindDraws()
	{
		if (BoundVertices)
			glBindBuffer(GL_ARRAY_BUFFER, 0);
		if (BoundIndices)
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
		BoundVertices = BoundIndices = 0;
	}


	void COGLES3Driver::bindVertices(GLuint buffer, u32 offset, E_VERTEX_TYPE type, u32 rest)
	{
		if (buffer == BoundVertices && offset == BoundVertexOffset && type == BoundVertexType)
			return;
		if (buffer != BoundVertices)
			glBindBuffer(GL_ARRAY_BUFFER, buffer);
		setVertexPointers(buffer_offset(offset), type, rest ? buffer_offset(rest) : nullptr);
		BoundVertices = buffer;
		BoundVertexOffset = offset;
		BoundVertexType = type;
	}


	void COGLES3Driver::bindIndices(GLuint buffer)
	{
		if (buffer != BoundIndices)
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
		BoundIndices = buffer;
	}


	s32 COGLES3Driver::stageVertices(const void* vertices, u32 count, E_VERTEX_TYPE type, bool twoD)
	{
		const u32 stride = getVertexPitchFromType(type);
		const auto [buffer, at] = SharedPools ? Ring.stage(vertices, count * stride, stride, twoD) :
				std::pair<GLuint, u32>();
		if (!buffer)
			return -1;
		bindVertices(buffer, 0, type);
		return (s32)(at / stride);
	}


	void COGLES3Driver::drawMeshBuffers(const scene::IMeshBuffer* const* buffers, u32 count)
	{
		flush2D();
		if (!MeshBatches)
		{
			CNullDriver::drawMeshBuffers(buffers, count);
			return;
		}

		bool statesSet = false;
		for (u32 i = 0; i < count; ++i)
		{
			const scene::IMeshBuffer* mb = buffers[i];
			SHWBufferLink* each = mb ? static_cast<SHWBufferLink*>(mb->getHWBuffer()) : nullptr;
			if (!each || each->Owner != this)
				each = getBufferLink(mb);
			SHWBufferLink_opengl* link = static_cast<SHWBufferLink_opengl*>(each);
			if (link && mb->getPrimitiveType() == scene::EPT_TRIANGLES &&
					(link->Pooled || (link->Mapped_Vertex != scene::EHM_NEVER &&
					link->Mapped_Index != scene::EHM_NEVER)))
			{
				const bool current = link->ChangedID_Vertex == mb->getChangedID_Vertex() &&
						link->ChangedID_Index == mb->getChangedID_Index() &&
						(link->Pooled ? link->IndexCount != 0 :
						link->vbo_verticesID && link->vbo_indicesID);
				if (!current)
					updateHardwareBuffer(link);
				const GLuint vertices = link->Pooled ? link->Vertices : link->vbo_verticesID;
				GLuint indices = link->Pooled ? link->Indices : link->vbo_indicesID;
				u32 first = link->Pooled ? link->FirstIndex * 2 : 0;
				//! As on Vulkan and Metal, quads take the shared order from its start, and indices
				//! that change between draws go through the frame's ring
				if (link->Pooled && link->Quads)
					indices = QuadOrderBuffer;
				else if (link->Pooled && link->Streamed && vertices)
				{
					const std::pair<GLuint, u32> staged = Ring.stage(mb->getIndices(),
							link->IndexCount * 2, 2);
					if (!staged.first)
						continue;
					indices = staged.first;
					first = staged.second;
				}
				//! Pooled vertices bind where their link keeps it
				const u32 offset = link->Pooled ? link->Binding : 0;
				const u32 base = link->Pooled ? link->BaseVertex : 0;
				const u32 rest = link->Pooled ? link->RestBinding : 0;
				if (vertices && indices)
				{
					if (!statesSet)
					{
						setRenderStates3DMode();
						statesSet = true;
					}
					link->LastUsed = 0;
					bindVertices(vertices, offset, mb->getVertexType(), rest);
					bindIndices(indices);
					const bool wide = mb->getIndexType() == EIT_32BIT;
					const GLenum mode = LastMaterial.Wireframe ? GL_LINES :
							LastMaterial.PointCloud ? GL_POINTS : GL_TRIANGLES;
					//! Mali before Valhall would scan the indices for their range at every draw
					if (link->Pooled)
						pGlDrawRangeElementsBaseVertex(mode, 0, link->VertexCount - 1,
								mb->getPrimitiveCount() * 3, GL_UNSIGNED_SHORT,
								buffer_offset(first), (GLint)base);
					else if (pGlDrawRangeElements)
						pGlDrawRangeElements(mode, 0, mb->getVertexCount() - 1,
								mb->getPrimitiveCount() * 3,
								wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, buffer_offset(first));
					else
						glDrawElements(mode, mb->getPrimitiveCount() * 3,
								wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, buffer_offset(first));
					PrimitivesDrawn += mb->getPrimitiveCount();
					continue;
				}
			}

			//! Others draw one by one, with no buffers bound
			if (link)
				drawHardwareBuffer(link);
			else if (mb)
				drawVertexPrimitiveList(mb->getVertices(), mb->getVertexCount(), mb->getIndices(),
						mb->getPrimitiveCount(), mb->getVertexType(), mb->getPrimitiveType(),
						mb->getIndexType());
		}
	}


	void COGLES3Driver::drawQuads2D(const ITexture* texture, const S3DVertex* quads, u32 count,
		const core::rect<s32>* clip, bool alpha, bool alphaChannel)
	{
		if (!count)
			return;

		if (!CacheHandler->getTextureCache().set(0, texture))
			return;

		setRenderStates2DMode(alpha, texture != nullptr, alphaChannel);
		set2DProjection(true);

		const core::dimension2d<u32>& renderTargetSize = getCurrentRenderTargetSize();

		if (clip)
		{
			glEnable(GL_SCISSOR_TEST);
			glScissor(clip->UpperLeftCorner.X, CurrentRenderTarget ? clip->UpperLeftCorner.Y :
				renderTargetSize.Height - clip->LowerRightCorner.Y,
				clip->getWidth(), clip->getHeight());
		}

		//! As on Vulkan and Metal, the quads go through the frame's ring in the shared order on the
		//! GPU; else from memory
		const s32 base = QuadOrderBuffer ? stageVertices(quads, count * 4, EVT_STANDARD, true) : -1;
		if (base >= 0)
			bindIndices(QuadOrderBuffer);
		else
		{
			unbindDraws();
			setVertexAttribs((1u << EVA_POSITION) | (1u << EVA_COLOR) |
					(texture ? 1u << EVA_TCOORD0 : 0u));
		}
		if (base < 0 && QuadOrder.empty())
		{
			QuadOrder.resize(DRIVER_QUAD_ORDER_QUADS * 6);
			fillQuadOrder(QuadOrder.data());
		}
		//! More quads than the shared order covers go in parts
		for (u32 done = 0; done < count; done += DRIVER_QUAD_ORDER_QUADS)
		{
			const u32 run = core::min_(count - done, DRIVER_QUAD_ORDER_QUADS);
			if (base >= 0)
			{
				pGlDrawRangeElementsBaseVertex(GL_TRIANGLES, 0, run * 4 - 1, run * 6,
						GL_UNSIGNED_SHORT, buffer_offset(0), base + done * 4);
				continue;
			}
			const S3DVertex* vertices = quads + done * 4;
			glVertexAttribPointer(EVA_POSITION, 3, GL_FLOAT, false, sizeof(S3DVertex),
				&vertices[0].Pos);
			glVertexAttribPointer(EVA_COLOR, 4, GL_UNSIGNED_BYTE, true, sizeof(S3DVertex),
				&vertices[0].Color);
			if (texture)
				glVertexAttribPointer(EVA_TCOORD0, 2, GL_FLOAT, false, sizeof(S3DVertex),
					&vertices[0].TCoords);
			glDrawElements(GL_TRIANGLES, run * 6, GL_UNSIGNED_SHORT, QuadOrder.data());
		}

		if (clip)
			glDisable(GL_SCISSOR_TEST);

		testGLError(__LINE__);
	}

	void COGLES3Driver::draw2DImageQuad(const video::ITexture* texture, u32 layer, bool flip)
	{
		if (!texture)
			return;

		//! The target's size covers the viewport; a flip puts the first row at the bottom, where a
		//! texture target, drawn upside down, has it already
		const core::dimension2di target(getCurrentRenderTargetSize());
		const core::dimension2di size(texture->getOriginalSize());
		const bool up = flip != (CurrentRenderTarget != nullptr);
		draw2DImage(texture, core::rect<s32>(0, 0, target.Width, target.Height),
			core::rect<s32>(0, up ? size.Height : 0, size.Width, up ? 0 : size.Height),
			nullptr, nullptr, true);
	}

	ITexture* COGLES3Driver::createDeviceDependentTexture(const io::path& name, IImage* image)
	{
		core::array<IImage*> imageArray(1);
		imageArray.push_back(image);

		COGLES3Texture* texture = new COGLES3Texture(name, imageArray, ETT_2D, this);

		return texture;
	}

	ITexture* COGLES3Driver::createDeviceDependentTextureCubemap(const io::path& name,
		const core::array<IImage*>& image)
	{
		COGLES3Texture* texture = new COGLES3Texture(name, image, ETT_CUBEMAP, this);

		return texture;
	}

	bool COGLES3Driver::makeTextureView(ITexture* texture, ITexture* array, u32 layer)
	{
		return TextureViews && static_cast<COGLES3Texture*>(texture)->viewLayer(
				static_cast<COGLES3Texture*>(array), layer);
	}

	ITexture* COGLES3Driver::createDeviceDependentTexture2DArray(const io::path& name,
		const core::array<IImage*>& images)
	{
		if (!TextureArrays || images.size() > MaxArrayLayers ||
				!fitsTexture(images[0]->getDimension()) ||
				IImage::isCompressedFormat(images[0]->getColorFormat()))
			return nullptr;

		COGLES3Texture* texture = new COGLES3Texture(name, images, ETT_2D_ARRAY, this);
		if (!texture->getOpenGLTextureName())
		{
			texture->drop();
			return nullptr;
		}
		return texture;
	}

	//! prints error if an error happened.
	bool COGLES3Driver::testGLError(int code)
	{
#ifdef _DEBUG
		GLenum g = glGetError();
		switch (g)
		{
			case GL_NO_ERROR:
				return false;
			case GL_INVALID_ENUM:
				os::Printer::log("GL_INVALID_ENUM", std::to_string(code).c_str(), ELL_ERROR);
				break;
			case GL_INVALID_VALUE:
				os::Printer::log("GL_INVALID_VALUE", std::to_string(code).c_str(), ELL_ERROR);
				break;
			case GL_INVALID_OPERATION:
				os::Printer::log("GL_INVALID_OPERATION", std::to_string(code).c_str(), ELL_ERROR);
				break;
			case GL_OUT_OF_MEMORY:
				os::Printer::log("GL_OUT_OF_MEMORY", std::to_string(code).c_str(), ELL_ERROR);
				break;
		};
		return true;
#else
		return false;
#endif
	}


	void COGLES3Driver::setRenderStates3DMode()
	{
		for (u32 i = 0; i < Feature.MaxTextureUnits; ++i)
			CacheHandler->getTextureCache().set(i, Material.getTexture(i), EST_ACTIVE_ON_CHANGE);

		const u32 type = Material.MaterialType;
		IMaterialRenderer* renderer = type <= EMT_ONETEXTURE_BLEND ?
			FixedPrograms[fixedProgram(Material.MaterialType)].Renderer :
			type < MaterialRenderers.size() ? MaterialRenderers[type].Renderer : nullptr;

		if (CurrentRenderMode != ERM_3D || ResetRenderStates || LastMaterial != Material)
		{
			// unset old material

			// unset last 3d material
			if (CurrentRenderMode == ERM_2D && MaterialRenderer2DActive)
			{
				MaterialRenderer2DActive->OnUnsetMaterial();
				MaterialRenderer2DActive = nullptr;
			}
			else if (LastMaterial.MaterialType != Material.MaterialType &&
					static_cast<u32>(LastMaterial.MaterialType) < MaterialRenderers.size())
				MaterialRenderers[LastMaterial.MaterialType].Renderer->OnUnsetMaterial();

			// set new material.
			if (renderer)
				renderer->OnSetMaterial(Material, LastMaterial, ResetRenderStates, nullptr);

			LastMaterial = Material;
			CacheHandler->correctCacheMaterial(LastMaterial);
			ResetRenderStates = false;
		}

		if (renderer)
			renderer->OnRender(nullptr, video::EVT_STANDARD);
		if (type <= EMT_ONETEXTURE_BLEND)
			setFixedUniforms(Material.MaterialType);

		CurrentRenderMode = ERM_3D;
	}

	//! Can be called by an IMaterialRenderer to make its work easier.
	void COGLES3Driver::setBasicRenderStates(const SMaterial& material,
		const SMaterial& lastmaterial, bool resetAllRenderStates)
	{
		// ZBuffer; GL numbers the functions as DRIVER_COMPARES, from GL_NEVER
		const u32 compare = driverDepthCompare(material);
		CacheHandler->setDepthTest(compare != ECFN_DISABLED);
		if (compare != ECFN_DISABLED)
			CacheHandler->setDepthFunc(GL_NEVER + DRIVER_COMPARES[compare]);

		// ZWrite
		if (getWriteZBuffer(material))
		{
			CacheHandler->setDepthMask(true);
		}
		else
		{
			CacheHandler->setDepthMask(false);
		}

		// Back face culling
		if ((material.FrontfaceCulling) && (material.BackfaceCulling))
		{
			CacheHandler->setCullFaceFunc(GL_FRONT_AND_BACK);
			CacheHandler->setCullFace(true);
		}
		else if (material.BackfaceCulling)
		{
			CacheHandler->setCullFaceFunc(GL_BACK);
			CacheHandler->setCullFace(true);
		}
		else if (material.FrontfaceCulling)
		{
			CacheHandler->setCullFaceFunc(GL_FRONT);
			CacheHandler->setCullFace(true);
		}
		else
		{
			CacheHandler->setCullFace(false);
		}

		// Color Mask
		CacheHandler->setColorMask(material.ColorMask);

		// glPolygonOffset(1, factor) back or (-1, -factor) forward, as COpenGLDriver sets it
		if (resetAllRenderStates ||
				lastmaterial.PolygonOffsetFactor != material.PolygonOffsetFactor ||
				lastmaterial.PolygonOffsetDirection != material.PolygonOffsetDirection)
		{
			const GLfloat side = !material.PolygonOffsetFactor ? 0.f :
					(material.PolygonOffsetDirection == EPO_BACK ? 1.f : -1.f);
			if (side)
			{
				glEnable(GL_POLYGON_OFFSET_FILL);
				glPolygonOffset(side, side * material.PolygonOffsetFactor);
			}
			else
				glDisable(GL_POLYGON_OFFSET_FILL);
		}

		// Texture parameters
		setTextureRenderStates(material);
	}

	//! Compare in SMaterial doesn't check texture parameters, so we should call this on each OnRender call.
	void COGLES3Driver::setTextureRenderStates(const SMaterial& material)
	{
		// Set textures to TU/TIU and apply filters to them

		for (s32 i = Feature.MaxTextureUnits - 1; i >= 0; --i)
		{
			const COGLES3Texture* tmpTexture = CacheHandler->getTextureCache()[i];

			if (!tmpTexture)
				continue;

			GLenum tmpTextureType = tmpTexture->getOpenGLTextureType();

			//! Both filters are set on any change of the flags or of mipmapping
			const bool mipMaps = material.UseMipMaps && tmpTexture->hasMipMaps();
			if (!tmpTexture->getStatesCache().IsCached || material.TextureLayer[i].BilinearFilter != tmpTexture->getStatesCache().BilinearFilter ||
				material.TextureLayer[i].TrilinearFilter !=
						tmpTexture->getStatesCache().TrilinearFilter ||
						mipMaps != tmpTexture->getStatesCache().MipMapStatus)
			{
				CacheHandler->setActiveTexture(GL_TEXTURE0 + i);
				// 32 bit floats filter only with OES_texture_float_linear
				const ECOLOR_FORMAT format = tmpTexture->getColorFormat();
				const bool smooth = (material.TextureLayer[i].BilinearFilter ||
						material.TextureLayer[i].TrilinearFilter) &&
						(format < ECF_R32F || format > ECF_A32B32G32R32F ||
						FeatureAvailable[IRR_GL_OES_texture_float_linear]);
				glTexParameteri(tmpTextureType, GL_TEXTURE_MAG_FILTER,
						smooth ? GL_LINEAR : GL_NEAREST);
				glTexParameteri(tmpTextureType, GL_TEXTURE_MIN_FILTER,
						!mipMaps ? (smooth ? GL_LINEAR : GL_NEAREST) :
					material.TextureLayer[i].TrilinearFilter ? GL_LINEAR_MIPMAP_LINEAR :
					material.TextureLayer[i].BilinearFilter ?
							GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);

				tmpTexture->getStatesCache().BilinearFilter = material.TextureLayer[i].BilinearFilter;
				tmpTexture->getStatesCache().TrilinearFilter = material.TextureLayer[i].TrilinearFilter;
				tmpTexture->getStatesCache().MipMapStatus = mipMaps;
			}

	#ifdef GL_EXT_texture_filter_anisotropic
			if (FeatureAvailable[COGLES3ExtensionHandler::IRR_GL_EXT_texture_filter_anisotropic] &&
				(!tmpTexture->getStatesCache().IsCached || material.TextureLayer[i].AnisotropicFilter != tmpTexture->getStatesCache().AnisotropicFilter))
			{
				CacheHandler->setActiveTexture(GL_TEXTURE0 + i);
				glTexParameteri(tmpTextureType, GL_TEXTURE_MAX_ANISOTROPY_EXT,
					material.TextureLayer[i].AnisotropicFilter>1 ? core::min_(MaxAnisotropy, material.TextureLayer[i].AnisotropicFilter) : 1);

				tmpTexture->getStatesCache().AnisotropicFilter = material.TextureLayer[i].AnisotropicFilter;
			}
	#endif

			if (!tmpTexture->getStatesCache().IsCached || material.TextureLayer[i].TextureWrapU != tmpTexture->getStatesCache().WrapU)
			{
				CacheHandler->setActiveTexture(GL_TEXTURE0 + i);
				glTexParameteri(tmpTextureType, GL_TEXTURE_WRAP_S, getTextureWrapMode(material.TextureLayer[i].TextureWrapU));
				tmpTexture->getStatesCache().WrapU = material.TextureLayer[i].TextureWrapU;
			}

			if (!tmpTexture->getStatesCache().IsCached || material.TextureLayer[i].TextureWrapV != tmpTexture->getStatesCache().WrapV)
			{
				CacheHandler->setActiveTexture(GL_TEXTURE0 + i);
				glTexParameteri(tmpTextureType, GL_TEXTURE_WRAP_T, getTextureWrapMode(material.TextureLayer[i].TextureWrapV));
				tmpTexture->getStatesCache().WrapV = material.TextureLayer[i].TextureWrapV;
			}

			tmpTexture->getStatesCache().IsCached = true;
		}
	}


	// Get OpenGL ES2.0 texture wrap mode from Irrlicht wrap mode.
	GLint COGLES3Driver::getTextureWrapMode(u8 clamp) const
	{
		switch (clamp)
		{
			case ETC_CLAMP:
			case ETC_CLAMP_TO_EDGE:
			case ETC_CLAMP_TO_BORDER:
				return GL_CLAMP_TO_EDGE;
			case ETC_MIRROR:
				return GL_REPEAT;
			default:
				return GL_REPEAT;
		}
	}


	//! sets the needed renderstates
	void COGLES3Driver::setRenderStates2DMode(bool alpha, bool texture, bool alphaChannel)
	{
		const bool modeChanged = CurrentRenderMode != ERM_2D;

		if (modeChanged)
		{
			// unset last 3d material
			if (CurrentRenderMode == ERM_3D)
			{
				if (static_cast<u32>(LastMaterial.MaterialType) < MaterialRenderers.size())
					MaterialRenderers[LastMaterial.MaterialType].Renderer->OnUnsetMaterial();
			}

			CurrentRenderMode = ERM_2D;
		}

		MaterialRenderer2DActive = MaterialRenderer2D;

		MaterialRenderer2DActive->OnSetMaterial(material2D(), LastMaterial, modeChanged, nullptr);
		LastMaterial = material2D();
		CacheHandler->correctCacheMaterial(LastMaterial);

		// no alphaChannel without texture
		alphaChannel &= texture;
		//! A texture's alpha only with its alpha channel, as OpenGL and CDriverCommon
		MaterialRenderer2DActive->setTextureUsage(texture,
			alphaSource2D(texture, alpha, alphaChannel));

		setBlendState(alpha || alphaChannel ? DRIVER_BLEND_ALPHA : 0);

		MaterialRenderer2DActive->OnRender(nullptr, video::EVT_STANDARD);
	}

	void COGLES3Driver::applyViewPort(const core::rect<s32>& vp)
	{
		//! A texture target, drawn upside down, counts its rows from the top
		CacheHandler->setViewport(vp.UpperLeftCorner.X, CurrentRenderTarget ? vp.UpperLeftCorner.Y :
			getCurrentRenderTargetSize().Height - vp.UpperLeftCorner.Y - vp.getHeight(),
			vp.getWidth(), vp.getHeight());
	}


	void COGLES3Driver::drawLines(const S3DVertex* vertices, u32 count, bool triangles)
	{
		setRenderStates3DMode();
		//! The fixed program without alpha test or texture, as on Vulkan and Metal; the
		//! material's program is bound again after the draw
		GLuint program;
		CacheHandler->getProgram(program);
		FixedPrograms[0].Renderer->startUseProgram();
		setFixedUniforms(EMT_SOLID, false);

		// a line has no facing, and the winding flips with its direction
		const bool culled = triangles &&
				(Material.FrontfaceCulling || Material.BackfaceCulling);
		if (culled)
			glDisable(GL_CULL_FACE);

		unbindDraws();
		setVertexAttribs((1u << EVA_POSITION) | (1u << EVA_COLOR));
		glVertexAttribPointer(EVA_POSITION, 3, GL_FLOAT, false, sizeof(S3DVertex), &(static_cast<const S3DVertex*>(vertices))[0].Pos);
		glVertexAttribPointer(EVA_COLOR, 4, GL_UNSIGNED_BYTE, true, sizeof(S3DVertex), &(static_cast<const S3DVertex*>(vertices))[0].Color);
		glDrawArrays(triangles ? GL_TRIANGLES : GL_LINES, 0, count);

		if (culled)
			glEnable(GL_CULL_FACE);
		CacheHandler->setProgram(program);
	}


	//! Returns type of video driver
	E_DRIVER_TYPE COGLES3Driver::getDriverType() const
	{
		return EDT_OGLES2;
	}


	//! Adds a new material renderer to the VideoDriver, using GLSL to render geometry.
	s32 COGLES3Driver::addHighLevelShaderMaterial(
			const c8* vertexShaderProgram,
			const c8* vertexShaderEntryPointName,
			E_VERTEX_SHADER_TYPE vsCompileTarget,
			const c8* pixelShaderProgram,
			const c8* pixelShaderEntryPointName,
			E_PIXEL_SHADER_TYPE psCompileTarget,
			const c8* geometryShaderProgram,
			const c8* geometryShaderEntryPointName,
			E_GEOMETRY_SHADER_TYPE gsCompileTarget,
			scene::E_PRIMITIVE_TYPE inType,
			scene::E_PRIMITIVE_TYPE outType,
			u32 verticesOut,
			IShaderConstantSetCallBack* callback,
			E_MATERIAL_TYPE baseMaterial,
			s32 userData)
	{
		//! A texture target turns y over as in the built-in programs: the game's main runs first
		//! under another name, the way ANGLE appends code to a main
		std::string vertex;
		if (vertexShaderProgram)
		{
			const c8* version = strncmp(vertexShaderProgram, "#version", 8) ? nullptr :
				strchr(vertexShaderProgram, '\n');
			const c8* body = version ? version + 1 : vertexShaderProgram;
			vertex = std::string(vertexShaderProgram, body - vertexShaderProgram) +
				"#define main irrMain\n" + body + "\n#undef main\nuniform float irrFlipY;\n"
				"void main()\n{\n\tirrMain();\n\tgl_Position.y *= irrFlipY;\n}\n";
		}

		s32 nr = -1;
		COGLES3MaterialRenderer* r = new COGLES3MaterialRenderer(
			this, nr, vertexShaderProgram ? vertex.c_str() : nullptr,
			pixelShaderProgram,
			callback, baseMaterial, userData);

		r->drop();

		if (callback && nr >= 0)
		{
			r->startUseProgram();
			callback->OnCreate(r, userData);
		}

		return nr;
	}


	//! Returns pointer to the IGPUProgrammingServices interface.
	IGPUProgrammingServices* COGLES3Driver::getGPUProgrammingServices()
	{
		return this;
	}

	ITexture* COGLES3Driver::addRenderTargetTexture(const core::dimension2d<u32>& size,
		const io::path& name, const ECOLOR_FORMAT format)
	{
		if (!fitsTexture(size))
			return nullptr;

		//disable mip-mapping
		bool generateMipLevels = getTextureCreationFlag(ETCF_CREATE_MIP_MAPS);
		setTextureCreationFlag(ETCF_CREATE_MIP_MAPS, false);

		// Without EXT_float_blend 32 bit float targets take no blending: their 16 bit forms do, as on
		// Vulkan
		const bool narrow = format >= ECF_R32F && format <= ECF_A32B32G32R32F &&
				!queryGLESFeature(COGLES3ExtensionHandler::IRR_GL_EXT_float_blend);
		COGLES3Texture* renderTargetTexture = new COGLES3Texture(name, size, ETT_2D,
				narrow ? (ECOLOR_FORMAT)(format - ECF_R32F + ECF_R16F) : format, this);
		addTexture(renderTargetTexture);
		renderTargetTexture->drop();

		//restore mip-mapping
		setTextureCreationFlag(ETCF_CREATE_MIP_MAPS, generateMipLevels);

		return renderTargetTexture;
	}

	ITexture* COGLES3Driver::addRenderTargetTextureCubemap(const irr::u32 sideLen,
		const io::path& name, const ECOLOR_FORMAT format)
	{
		//disable mip-mapping
		bool generateMipLevels = getTextureCreationFlag(ETCF_CREATE_MIP_MAPS);
		setTextureCreationFlag(ETCF_CREATE_MIP_MAPS, false);

		bool supportForFBO = (Feature.ColorAttachment > 0);

		const core::dimension2d<u32> size(sideLen, sideLen);
		core::dimension2du destSize(size);

		if (!supportForFBO)
		{
			destSize = core::dimension2d<u32>(core::min_(size.Width, ScreenSize.Width), core::min_(size.Height, ScreenSize.Height));
			destSize = destSize.getOptimalSize((size == size.getOptimalSize()), false, false);
		}

		COGLES3Texture* renderTargetTexture = new COGLES3Texture(name, destSize, ETT_CUBEMAP,
			format, this);
		addTexture(renderTargetTexture);
		renderTargetTexture->drop();

		//restore mip-mapping
		setTextureCreationFlag(ETCF_CREATE_MIP_MAPS, generateMipLevels);

		return renderTargetTexture;
	}


	//! Returns the maximum amount of primitives
	u32 COGLES3Driver::getMaximalPrimitiveCount() const
	{
		return 0x7fffffff;
	}

	bool COGLES3Driver::setRenderTargetEx(IRenderTarget* target, u16 clearFlag, SColor clearColor,
		f32 clearDepth, u8 clearStencil)
	{
		flush2D();
		if (target && target->getDriverType() != EDT_OGLES2)
		{
			os::Printer::log("Fatal Error: Tried to set a render target not owned by OGLES2 driver.", ELL_ERROR);
			return false;
		}

		core::dimension2d<u32> destRenderTargetSize(0, 0);

		//! A texture target's depth and stencil are not read after its pass
		if (CurrentRenderTarget && CurrentRenderTarget != target && pGlInvalidateFramebuffer)
		{
			const GLenum attachments[] = { GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT };
			pGlInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachments);
		}

		if (target)
		{
			COGLES3RenderTarget* renderTarget = static_cast<COGLES3RenderTarget*>(target);
			// The last switch dropped its depth, so it starts cleared as on Metal and Vulkan
			if (target != CurrentRenderTarget)
				clearFlag |= ECBF_DEPTH | ECBF_STENCIL;

			CacheHandler->setFBO(renderTarget->getBufferID());
			renderTarget->update();

			destRenderTargetSize = renderTarget->getSize();
		}
		else
		{
			GLuint frameBufferID = 0;

#if defined(_IRR_COMPILE_WITH_SDL_DEVICE_) && defined(_IRR_IOS_PLATFORM_)
			if (!ContextManager)
			{
				frameBufferID = (GLuint)SDL_GetNumberProperty(
						SDL_GetWindowProperties(SDLDevice->getWindow()),
						SDL_PROP_WINDOW_UIKIT_OPENGL_FRAMEBUFFER_NUMBER, 0);
			}
#endif

			CacheHandler->setFBO(frameBufferID);

			destRenderTargetSize = core::dimension2d<u32>(0, 0);
		}

		CurrentRenderTargetSize = destRenderTargetSize;

		// Blending takes the screen's alpha as 1, and a texture target is drawn upside down, so
		// both are set again on a move to or from the screen
		if (!target != !CurrentRenderTarget)
		{
			ResetRenderStates = true;
			glFrontFace(target ? GL_CCW : GL_CW);
		}
		CurrentRenderTarget = target;
		resetViewPort();

		clearBuffers(clearFlag, clearColor, clearDepth, clearStencil);

		return true;
	}

	void COGLES3Driver::clearBuffers(u16 flag, SColor color, f32 depth, u8 stencil)
	{
		flush2D();
		GLbitfield mask = 0;
		u8 colorMask = 0;
		bool depthMask = false;

		CacheHandler->getColorMask(colorMask);
		CacheHandler->getDepthMask(depthMask);

		if (flag & ECBF_COLOR)
		{
			CacheHandler->setColorMask(ECP_ALL);

			const f32 inv = 1.0f / 255.0f;
			glClearColor(color.getRed() * inv, color.getGreen() * inv,
				color.getBlue() * inv, color.getAlpha() * inv);

			mask |= GL_COLOR_BUFFER_BIT;
		}

		if (flag & ECBF_DEPTH)
		{
			CacheHandler->setDepthMask(true);
			glClearDepthf(depth);
			mask |= GL_DEPTH_BUFFER_BIT;
		}

		if (flag & ECBF_STENCIL || (flag & ECBF_DEPTH && GmemBins))
		{
			glClearStencil(flag & ECBF_STENCIL ? stencil : 0);
			mask |= GL_STENCIL_BUFFER_BIT;
		}

		//! Mid-pass a viewport smaller than the target clears only itself
		const core::dimension2d<u32>& size = getCurrentRenderTargetSize();
		const bool part = ViewPort != core::rect<s32>(0, 0, (s32)size.Width, (s32)size.Height);
		if (mask && part)
		{
			glEnable(GL_SCISSOR_TEST);
			glScissor(ViewPort.UpperLeftCorner.X, CurrentRenderTarget ? ViewPort.UpperLeftCorner.Y :
				size.Height - ViewPort.LowerRightCorner.Y, ViewPort.getWidth(), ViewPort.getHeight());
		}

		if (mask)
			glClear(mask);

		if (mask && part)
			glDisable(GL_SCISSOR_TEST);

		CacheHandler->setColorMask(colorMask);
		CacheHandler->setDepthMask(depthMask);
	}


	//! Returns an image created from the last rendered frame.
	// We want to read the front buffer to get the latest render finished.
	// This is not possible under ogl-es, though, so one has to call this method
	// outside of the render loop only.
	IImage* COGLES3Driver::createScreenShot(video::ECOLOR_FORMAT format,
		video::E_RENDER_TARGET target)
	{
		flush2D();
		if (target==video::ERT_MULTI_RENDER_TEXTURES || target==video::ERT_RENDER_TEXTURE || target==video::ERT_STEREO_BOTH_BUFFERS)
			return nullptr;

		IImage* newImage = new CImage(ECF_A8R8G8B8, ScreenSize);
		u8* pixels = static_cast<u8*>(newImage->getData());
		if (!pixels)
		{
			newImage->drop();
			return nullptr;
		}

		glReadPixels(0, 0, ScreenSize.Width, ScreenSize.Height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
		testGLError(__LINE__);

		// opengl images are vertically flipped, so we have to fix that here.
		newImage->flip(true, false);

		// also GL_RGBA doesn't match the internal encoding of the image (which is BGRA)
		CColorConverter::convert_A8R8G8B8toA8B8G8R8(pixels, ScreenSize.getArea(), pixels);

		if (testGLError(__LINE__))
		{
			newImage->drop();
			return nullptr;
		}
		return newImage;
	}

	void COGLES3Driver::removeTexture(ITexture* texture)
	{
		flush2D();
		CacheHandler->getTextureCache().remove(texture);
		CNullDriver::removeTexture(texture);
	}

	core::dimension2du COGLES3Driver::getMaxTextureSize() const
	{
		return core::dimension2du(MaxTextureSize, MaxTextureSize);
	}

	//! In E_BLEND_FACTOR order; factors past EBF_SRC_ALPHA_SATURATE read as zero
	static constexpr GLenum GLES2_BLEND_FACTORS[16] = {
		GL_ZERO,                // EBF_ZERO
		GL_ONE,                 // EBF_ONE
		GL_DST_COLOR,           // EBF_DST_COLOR
		GL_ONE_MINUS_DST_COLOR, // EBF_ONE_MINUS_DST_COLOR
		GL_SRC_COLOR,           // EBF_SRC_COLOR
		GL_ONE_MINUS_SRC_COLOR, // EBF_ONE_MINUS_SRC_COLOR
		GL_SRC_ALPHA,           // EBF_SRC_ALPHA
		GL_ONE_MINUS_SRC_ALPHA, // EBF_ONE_MINUS_SRC_ALPHA
		GL_DST_ALPHA,           // EBF_DST_ALPHA
		GL_ONE_MINUS_DST_ALPHA, // EBF_ONE_MINUS_DST_ALPHA
		GL_SRC_ALPHA_SATURATE,  // EBF_SRC_ALPHA_SATURATE
	};

	//! In the order of DRIVER_BLEND_OPERATIONS
	static constexpr GLenum GLES2_BLEND_OPERATIONS[5] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT,
		GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };

	void COGLES3Driver::setBlendState(u32 blend)
	{
		CacheHandler->setBlend(blend != 0);
		if (!blend)
			return;
		CacheHandler->setBlendEquation(
			GLES2_BLEND_OPERATIONS[DRIVER_BLEND_OPERATIONS[blend >> 16]]);
		CacheHandler->setBlendFuncSeparate(GLES2_BLEND_FACTORS[blend >> 4 & 15],
			GLES2_BLEND_FACTORS[blend & 15], GLES2_BLEND_FACTORS[blend >> 12 & 15],
			GLES2_BLEND_FACTORS[blend >> 8 & 15]);
	}

	bool COGLES3Driver::getColorFormatParameters(ECOLOR_FORMAT format, GLint& internalFormat,
		GLenum& pixelFormat, GLenum& pixelType, void(**converter)(const void*, u32, void*)) const
	{
		bool supported = false;
		internalFormat = GL_RGBA;
		pixelFormat = GL_RGBA;
		pixelType = GL_UNSIGNED_BYTE;
		*converter = nullptr;

		switch (format)
		{
		case ECF_A1R5G5B5:
			supported = true;
			internalFormat = GL_RGB5_A1;
			pixelFormat = GL_RGBA;
			pixelType = GL_UNSIGNED_SHORT_5_5_5_1;
			*converter = CColorConverter::convert_A1R5G5B5toR5G5B5A1;
			break;
		case ECF_R5G6B5:
			supported = true;
			internalFormat = GL_RGB565;
			pixelFormat = GL_RGB;
			pixelType = GL_UNSIGNED_SHORT_5_6_5;
			break;
		case ECF_R8G8B8:
			supported = true;
			internalFormat = GL_RGB8;
			pixelFormat = GL_RGB;
			pixelType = GL_UNSIGNED_BYTE;
			break;
		case ECF_A8R8G8B8:
			supported = true;
			if (queryGLESFeature(COGLES3ExtensionHandler::IRR_GL_IMG_texture_format_BGRA8888) ||
				queryGLESFeature(COGLES3ExtensionHandler::IRR_GL_EXT_texture_format_BGRA8888) ||
				queryGLESFeature(COGLES3ExtensionHandler::IRR_GL_APPLE_texture_format_BGRA8888))
			{
				// With the extensions the internal format equals the format
				internalFormat = GL_BGRA;
				pixelFormat = GL_BGRA;
			}
			else
			{
				internalFormat = GL_RGBA8;
				pixelFormat = GL_RGBA;
				*converter = CColorConverter::convert_A8R8G8B8toA8B8G8R8;
			}
			pixelType = GL_UNSIGNED_BYTE;
			break;
#ifdef GL_ES_VERSION_3_0 // TO-DO - fix when extension name will be available
		case ECF_ETC2_RGB:
			supported = true;
			internalFormat = GL_COMPRESSED_RGB8_ETC2;
			pixelFormat = GL_RGB;
			pixelType = GL_COMPRESSED_RGB8_ETC2;
			break;
#endif
#ifdef GL_ES_VERSION_3_0 // TO-DO - fix when extension name will be available
		case ECF_ETC2_ARGB:
			supported = true;
			internalFormat = GL_COMPRESSED_RGBA8_ETC2_EAC;
			pixelFormat = GL_RGBA;
			pixelType = GL_COMPRESSED_RGBA8_ETC2_EAC;
			break;
#endif
		case ECF_D16:
			supported = true;
			internalFormat = GL_DEPTH_COMPONENT16;
			pixelFormat = GL_DEPTH_COMPONENT;
			pixelType = GL_UNSIGNED_SHORT;
			break;
		case ECF_D32:
			supported = true;
			internalFormat = GL_DEPTH_COMPONENT32F;
			pixelFormat = GL_DEPTH_COMPONENT;
			pixelType = GL_FLOAT;
			break;
		case ECF_D24S8:
			supported = true;
			internalFormat = GL_DEPTH24_STENCIL8;
			pixelFormat = GL_DEPTH_STENCIL;
			pixelType = GL_UNSIGNED_INT_24_8;
			break;
		case ECF_R8:
			supported = true;
			internalFormat = GL_R8;
			pixelFormat = GL_RED;
			pixelType = GL_UNSIGNED_BYTE;
			break;
		case ECF_R8G8:
			supported = true;
			internalFormat = GL_RG8;
			pixelFormat = GL_RG;
			pixelType = GL_UNSIGNED_BYTE;
			break;
		case ECF_R16:
			break;
		case ECF_R16G16:
			break;
		case ECF_R16F:
			supported = true;
			internalFormat = GL_R16F;
			pixelFormat = GL_RED;
			pixelType = GL_HALF_FLOAT;
			break;
		case ECF_G16R16F:
			supported = true;
			internalFormat = GL_RG16F;
			pixelFormat = GL_RG;
			pixelType = GL_HALF_FLOAT;
			break;
		case ECF_A16B16G16R16F:
			supported = true;
			internalFormat = GL_RGBA16F;
			pixelFormat = GL_RGBA;
			pixelType = GL_HALF_FLOAT;
			break;
		case ECF_R32F:
			supported = true;
			internalFormat = GL_R32F;
			pixelFormat = GL_RED;
			pixelType = GL_FLOAT;
			break;
		case ECF_G32R32F:
			supported = true;
			internalFormat = GL_RG32F;
			pixelFormat = GL_RG;
			pixelType = GL_FLOAT;
			break;
		case ECF_A32B32G32R32F:
			supported = true;
			internalFormat = GL_RGBA32F;
			pixelFormat = GL_RGBA;
			pixelType = GL_FLOAT;
			break;
		default:
			break;
		}

		return supported;
	}

	bool COGLES3Driver::queryTextureFormat(ECOLOR_FORMAT format) const
	{
		GLint dummyInternalFormat;
		GLenum dummyPixelFormat;
		GLenum dummyPixelType;
		void (*dummyConverter)(const void*, u32, void*);
		return getColorFormatParameters(format, dummyInternalFormat, dummyPixelFormat, dummyPixelType, &dummyConverter);
	}

	COGLES3CacheHandler* COGLES3Driver::getCacheHandler() const
	{
		return CacheHandler;
	}


} // end namespace
} // end namespace

#endif // _IRR_COMPILE_WITH_OGLES2_

namespace irr
{
namespace video
{

#ifndef _IRR_COMPILE_WITH_OGLES2_
class IVideoDriver;
class IContextManager;
#endif

#ifdef _IRR_COMPILE_WITH_SDL_DEVICE_
IVideoDriver* createOGLES3Driver(const SIrrlichtCreationParameters& params,
		io::IFileSystem* io, CIrrDeviceSDL* device, IContextManager* contextManager)
{
#ifdef _IRR_COMPILE_WITH_OGLES2_
	COGLES3Driver* driver = new COGLES3Driver(params, io, device, contextManager);
	driver->genericDriverInit(params.WindowSize, params.Stencilbuffer);	// don't call in constructor, it uses virtual function calls of driver
	return driver;
#else
	return nullptr;
#endif //  _IRR_COMPILE_WITH_OGLES2_
}
#endif // _IRR_COMPILE_WITH_SDL_DEVICE_

} // end namespace
} // end namespace
