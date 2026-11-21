// Copyright (C) 2026 Maksym H.
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in Irrlicht.h

#include "CMetalDriver.h"

#ifdef _IRR_COMPILE_WITH_METAL_

#include "CIrrDeviceSDL.h"
#include "CColorConverter.h"
#include "CImage.h"
#include "EVertexAttributes.h"
#include "IRenderTarget.h"
#include "IFileSystem.h"
#include "IReadFile.h"
#include "os.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

//! metal-cpp's implementation, in exactly 1 translation unit
#define NS_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <QuartzCore/QuartzCore.hpp>
#include <TargetConditionals.h>

namespace irr::video
{

static constexpr u32 METAL_FRAMES_IN_FLIGHT = 3;
//! Seconds a frame slot and a pipeline build may take; past them the GPU or its compiler is taken
//! as stopped for good
static constexpr int64_t METAL_SLOT_SECONDS = 10;
static constexpr int64_t METAL_PIPELINE_SECONDS = 30;


//! Bytes per ring block
static constexpr u32 METAL_RING_BYTES = 2 << 20;
//! End of each block only 2D takes: the interface draws when the ring cannot grow
static constexpr u32 METAL_RING_2D_BYTES = 512 << 10;

//! Bytes per heap of textures, and the sizes a heap takes: a texture of a memory page or less
//! in a heap takes no more on its own, a large one gains little and leaves holes hard to fill
static constexpr u32 METAL_HEAP_BYTES = 4 << 20;
static constexpr u32 METAL_HEAP_OVER = 16 << 10;
static constexpr u32 METAL_HEAP_UP_TO = 512 << 10;
//! Metal's alignment for vertex and index offsets
static constexpr u32 METAL_STAGE_ALIGNMENT = 4;

//! Driver buffer slots, above those the game's programs use; the build puts the stages' uniform
//! blocks there
static constexpr u32 METAL_VERTEX_INDEX = 30;
static constexpr u32 METAL_UNIFORM_INDEX = 28;
static constexpr u32 METAL_FOG_INDEX = 29;

//! The driver's stages as MSL in its shader folder: fixed vertex, fixed fragment, depth clear
static const c8* const METAL_DRIVER_STAGES[3] = { "vs_fixed3d.metal", "fs_fixed3d.metal",
		"vs_depth_ndc.metal" };

#if defined(_IRR_OSX_PLATFORM_)
//! Frames a paused display link lives on before it is invalidated: invalidating under a callback
//! QuartzCore has already queued for it crashes
static constexpr u32 METAL_LINK_RETIRE_FRAMES = 3;

//! CMetalDisplayLink.mm: a CAMetalDisplayLink on the layer at fps frames a second, null before
//! macOS 14
NS::Object* createDisplayLink(CA::MetalLayer* layer, f32 fps);
void setDisplayLinkRate(NS::Object* link, f32 fps);
//! A paused link calls nothing back and holds no drawable; the layer still refuses nextDrawable
void pauseDisplayLink(NS::Object* link, bool paused);
//! Runs the main run loop until the link hands over a drawable, at most 50 ms
void waitForDisplayLink(NS::Object* link);
//! That drawable, owned by the caller, after the same wait; null if none came
CA::MetalDrawable* takeDisplayLinkDrawable(NS::Object* link);
#endif


//! Says once per reason what the driver could not do, so a crash report carries it
static void reportFailure(const c8* what)
{
	driverReportFailure("Metal", what);
}


//! A frame's commands; when they fail on the GPU the error tells how far each pass got
static MTL::CommandBuffer* newFrameCommands(MTL::CommandQueue* queue)
{
	if (__builtin_available(macOS 11.0, *))
	{
		const NS::SharedPtr<MTL::CommandBufferDescriptor> desc =
				NS::TransferPtr(MTL::CommandBufferDescriptor::alloc()->init());
		desc->setErrorOptions(MTL::CommandBufferErrorOptionEncoderExecutionStatus);
		return queue->commandBuffer(desc.get());
	}
	return queue->commandBuffer();
}


//! The passes of failed commands that did not complete, as ", screen faulted"
static std::string failedPasses(MTL::CommandBuffer* buffer)
{
	static const c8* const states[] = { "unknown", "completed", "affected", "pending", "faulted" };
	std::string passes;
	const NS::Dictionary* info = buffer->error() ? buffer->error()->userInfo() : nullptr;
	if (!info)
		return passes;
	if (__builtin_available(macOS 11.0, *))
	{
		const NS::Array* encoders = info->object<NS::Array>(MTL::CommandBufferEncoderInfoErrorKey);
		for (NS::UInteger i = 0; encoders && i < encoders->count(); ++i)
		{
			const auto* encoder = encoders->object<MTL::CommandBufferEncoderInfo>(i);
			const MTL::CommandEncoderErrorState state = encoder->errorState();
			if (state == MTL::CommandEncoderErrorStateCompleted)
				continue;
			passes += ", ";
			passes += encoder->label() ? encoder->label()->utf8String() : "unnamed";
			passes += " ";
			passes += (u32)state < 5 ? states[state] : "unknown";
		}
	}
	return passes;
}


//! Apple GPUs take shared textures, other unified memory managed ones; a discrete GPU keeps
//! private ones, as managed ones there hold a second copy, and fills them through a buffer
static MTL::StorageMode textureStorage(MTL::Device* device)
{
	return !device->hasUnifiedMemory() ? MTL::StorageModePrivate :
			device->supportsFamily(MTL::GPUFamilyApple1) ? MTL::StorageModeShared :
			MTL::StorageModeManaged;
}

//! Buffers the GPU reads over many frames: a discrete GPU reads managed ones from its own memory;
//! iOS has no managed memory, though its simulator reports no unified memory
static MTL::ResourceOptions lastingBufferStorage(MTL::Device* device)
{
#if defined(_IRR_OSX_PLATFORM_)
	if (!device->hasUnifiedMemory())
		return MTL::ResourceStorageModeManaged;
#endif
	return MTL::ResourceStorageModeShared;
}

//! Apple GPUs before family 3 (A8) take 8192 a side, later ones and Macs 16384
static u32 maxTextureSide(MTL::Device* device)
{
	return device->supportsFamily(MTL::GPUFamilyApple3) ||
			device->supportsFamily(MTL::GPUFamilyMac1) ? 16384 : 8192;
}

//! Whether a sampler may filter textures of 32 bit floats; before macOS 11 only Mac GPUs, which do
static bool filtersFloat32(MTL::Device* device)
{
	if (__builtin_available(macOS 11.0, *))
		return device->supports32BitFloatFiltering();
	return true;
}

//! The float colour formats a render target takes, invalid for the others
static MTL::PixelFormat floatTargetFormat(ECOLOR_FORMAT format)
{
	static constexpr MTL::PixelFormat formats[ECF_A32B32G32R32F - ECF_R16F + 1] = {
		MTL::PixelFormatR16Float,    // ECF_R16F
		MTL::PixelFormatRG16Float,   // ECF_G16R16F
		MTL::PixelFormatRGBA16Float, // ECF_A16B16G16R16F
		MTL::PixelFormatR32Float,    // ECF_R32F
		MTL::PixelFormatRG32Float,   // ECF_G32R32F
		MTL::PixelFormatRGBA32Float, // ECF_A32B32G32R32F
	};
	if (format < ECF_R16F || format > ECF_A32B32G32R32F)
		return MTL::PixelFormatInvalid;
	return formats[format - ECF_R16F];
}

static NS::SharedPtr<NS::AutoreleasePool> newAutoreleasePool()
{
	return NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
}


//! Textures whose mip levels the GPU builds before the next frame runs
using SMetalMipmaps = std::vector<NS::SharedPtr<MTL::Texture> >;

//! Heaps of the shared textures: on its own a texture of a memory page or more takes a page over
using SMetalHeaps = std::vector<NS::SharedPtr<MTL::Heap> >;


//! A shared texture from the newest heap with room or from a new heap; any other on its own
static NS::SharedPtr<MTL::Texture> newTexture(MTL::Device* device, MTL::TextureDescriptor* desc,
		SMetalHeaps* heaps)
{
	const MTL::SizeAndAlign need = heaps && desc->storageMode() == MTL::StorageModeShared ?
			device->heapTextureSizeAndAlign(desc) : MTL::SizeAndAlign{ 0, 0 };
	if (need.size > METAL_HEAP_OVER && need.size <= METAL_HEAP_UP_TO)
	{
		for (auto heap = heaps->rbegin(); heap != heaps->rend(); ++heap)
			if ((*heap)->maxAvailableSize(need.align) >= need.size)
				if (MTL::Texture* texture = (*heap)->newTexture(desc))
					return NS::TransferPtr(texture);

		const NS::SharedPtr<MTL::HeapDescriptor> room = NS::TransferPtr(
				MTL::HeapDescriptor::alloc()->init());
		room->setStorageMode(MTL::StorageModeShared);
		//! Tracked, so the levels a blit builds are done before a draw reads any of the heap
		room->setHazardTrackingMode(MTL::HazardTrackingModeTracked);
		room->setSize(METAL_HEAP_BYTES);
		//! A heap that gives no texture is not kept
		const NS::SharedPtr<MTL::Heap> heap = NS::TransferPtr(device->newHeap(room.get()));
		if (MTL::Texture* texture = heap ? heap->newTexture(desc) : nullptr)
		{
			heaps->push_back(heap);
			return NS::TransferPtr(texture);
		}
	}
	return NS::TransferPtr(device->newTexture(desc));
}


//! Same bit layouts; Metal names packed formats from the lowest bit
static MTL::PixelFormat texelFormat(ECOLOR_FORMAT format)
{
	return format == ECF_A1R5G5B5 ? MTL::PixelFormatBGR5A1Unorm : (format == ECF_R5G6B5 ?
			MTL::PixelFormatB5G6R5Unorm : MTL::PixelFormatBGRA8Unorm);
}


class CMetalTexture : public CDriverTexture
{
public:
	CMetalTexture(const io::path& name, IImage* image, MTL::CommandQueue* queue,
			ECOLOR_FORMAT format, bool keepImage, bool fits, const u64* frames, const u64* commits,
			SMetalMipmaps* mipmaps, std::vector<CMetalTexture*>* unmade, SMetalHeaps* heaps)
		: CDriverTexture(name, EDT_METAL, image, format, keepImage), Frames(frames),
		Commits(commits), Mipmaps(mipmaps), Queue(queue), Unmade(unmade), Heaps(heaps)
	{
		HasMipMaps = Mipmaps && (Size.Width > 1 || Size.Height > 1);

		//! A texture of no size or larger than the device takes stays empty
		if (!fits)
			os::Printer::log(
					"Metal leaves empty a texture of no size or larger than the device takes",
					name.c_str(), ELL_ERROR);
		else if (!make())
		{
			//! Without memory the pixels wait for a frame that has it
			waitForMemory(image, keepImage);
			Unmade->push_back(this);
			return;
		}
		upload((Image ? Image : image)->getData());
		settle(keepImage);
	}

	~CMetalTexture() IRR_OVERRIDE
	{
		if (Unmade)
			Unmade->erase(std::remove(Unmade->begin(), Unmade->end(), this), Unmade->end());
		//! Metal autoreleases on release, and the game drops textures outside a frame
		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		Texture.reset();
	}

	//! Makes the texture of one that waits for memory
	bool remake()
	{
		if (!make())
			return false;
		upload(Image->getData());
		settle(Keep);
		return true;
	}

	//! Render target texture for colour or depth, GPU only
	CMetalTexture(const io::path& name, const core::dimension2d<u32>& size, ECOLOR_FORMAT format,
			MTL::Device* device, bool memorylessDepth)
		: CDriverTexture(name, EDT_METAL)
	{
		//! Colour is BGRA8 unless a float format is asked for, depth always 32 bit float
		const bool depth = IImage::isDepthFormat(format);
		const MTL::PixelFormat color = floatTargetFormat(format);
		setFormatAndSize(format, depth || color != MTL::PixelFormatInvalid ? format : ECF_A8R8G8B8,
				size);
		IsRenderTarget = true;
		Filterable = filtersFloat32(device) || (color != MTL::PixelFormatR32Float &&
				color != MTL::PixelFormatRG32Float && color != MTL::PixelFormatRGBA32Float);

		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(depth ?
				MTL::PixelFormatDepth32Float : (color != MTL::PixelFormatInvalid ? color :
				MTL::PixelFormatBGRA8Unorm), Size.Width, Size.Height, false);
		desc->setUsage(depth ? MTL::TextureUsageRenderTarget :
				MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
		//! Every pass clears depth and keeps none of it
		desc->setStorageMode(depth && memorylessDepth ? MTL::StorageModeMemoryless :
				MTL::StorageModePrivate);
		Texture = NS::TransferPtr(device->newTexture(desc));
		if (!Texture)
			reportFailure("newTexture for a render target");
	}

	//! A 2D array of images of one size, a layer each, without levels; the processor keeps no copy
	CMetalTexture(const io::path& name, const core::array<IImage*>& images,
			MTL::CommandQueue* queue, ECOLOR_FORMAT format, const u64* frames, SMetalHeaps* heaps)
		: CDriverTexture(name, EDT_METAL), Frames(frames), Queue(queue), Heaps(heaps),
		Layers(images.size())
	{
		Type = ETT_2D_ARRAY;
		setFormatAndSize(images[0]->getColorFormat(), format, images[0]->getDimension());

		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(
				texelFormat(ColorFormat), Size.Width, Size.Height, false);
		desc->setTextureType(MTL::TextureType2DArray);
		desc->setArrayLength(Layers);
		desc->setUsage(MTL::TextureUsageShaderRead);
		desc->setStorageMode(textureStorage(queue->device()));
		Texture = newTexture(queue->device(), desc, Heaps);
		if (!Texture)
		{
			reportFailure("newTexture for an array");
			return;
		}

		const u32 bytes = Pitch * Size.Height;
		const MTL::Region region = MTL::Region::Make2D(0, 0, Size.Width, Size.Height);
		//! A texture the processor can't see is filled through one buffer of all layers
		NS::SharedPtr<MTL::Buffer> staged;
		if (Texture->storageMode() == MTL::StorageModePrivate)
		{
			staged = NS::TransferPtr(queue->device()->newBuffer(bytes * Layers,
					MTL::ResourceStorageModeShared));
			if (!staged)
			{
				reportFailure("newBuffer to upload an array");
				Texture.reset();
				return;
			}
		}
		for (u32 i = 0; i < Layers; i++)
		{
			IImage* layer = inFormat(images[i], ColorFormat);
			if (staged)
				memcpy((u8*)staged->contents() + (size_t)bytes * i, layer->getData(), bytes);
			else
				Texture->replaceRegion(region, 0, i, layer->getData(), Pitch, bytes);
			layer->drop();
		}
		if (staged)
		{
			MTL::CommandBuffer* commands = Queue->commandBuffer();
			MTL::BlitCommandEncoder* blit = commands->blitCommandEncoder();
			for (u32 i = 0; i < Layers; i++)
				blit->copyFromBuffer(staged.get(), (NS::UInteger)bytes * i, Pitch, bytes,
						region.size, Texture.get(), i, 0, region.origin);
			blit->endEncoding();
			commands->commit();
		}
	}

	MTL::Texture* handle() const { return Texture.get(); }

	//! Makes the texture a view of a layer of an array of its format, freeing its own memory
	bool viewLayer(CMetalTexture* array, u32 layer)
	{
		if (!Texture || ViewOf || Texture->textureType() != MTL::TextureType2D || !array->Texture ||
				array->Texture->textureType() != MTL::TextureType2DArray ||
				layer >= array->Texture->arrayLength() ||
				array->Texture->pixelFormat() != Texture->pixelFormat())
			return false;
		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		MTL::Texture* view = array->Texture->newTextureView(Texture->pixelFormat(),
				MTL::TextureType2D, NS::Range::Make(0, 1), NS::Range::Make(layer, 1));
		if (!view)
			return false;
		Texture = NS::TransferPtr(view);
		holdArray(array, layer);
		return true;
	}

	//! Whether a sampler may filter it
	bool filterable() const { return Filterable; }

	//! The texture a draw of this frame reads
	MTL::Texture* drawn() const
	{
		if (Frames)
			DrawnAt = *Frames;
		return Texture.get();
	}

private:
	bool made() const IRR_OVERRIDE { return Texture.get() && Layers == 1; }

	void read(IImage* into) IRR_OVERRIDE
	{
		const MTL::Region region = MTL::Region::Make2D(0, 0, Size.Width, Size.Height);
		//! A view reads after its writes, which go in queue order
		if (Texture->storageMode() != MTL::StorageModePrivate && !ViewOf)
		{
			Texture->getBytes(into->getData(), Pitch, region, 0);
			return;
		}

		//! Copied out after the GPU work queued so far
		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		const u32 bytes = Pitch * Size.Height;
		const NS::SharedPtr<MTL::Buffer> staged = NS::TransferPtr(
				Queue->device()->newBuffer(bytes, MTL::ResourceStorageModeShared));
		if (!staged)
		{
			reportFailure("newBuffer to read a texture");
			return;
		}
		MTL::CommandBuffer* commands = Queue->commandBuffer();
		MTL::BlitCommandEncoder* blit = commands->blitCommandEncoder();
		blit->copyFromTexture(Texture.get(), 0, 0, region.origin, region.size,
				staged.get(), 0, Pitch, bytes);
		blit->endEncoding();
		commands->commit();
		commands->waitUntilCompleted();
		memcpy(into->getData(), staged->contents(), bytes);
	}

	void write(const IImage* pixels) IRR_OVERRIDE { upload(pixels->getData()); }

	bool make()
	{
		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(
				texelFormat(ColorFormat), Size.Width, Size.Height, HasMipMaps);
		desc->setUsage(MTL::TextureUsageShaderRead);
		desc->setStorageMode(textureStorage(Queue->device()));
		Texture = newTexture(Queue->device(), desc, Heaps);
		if (!Texture)
			reportFailure("newTexture");
		MadeAt = *Commits;
		return Texture.get();
	}

	void upload(const void* pixels)
	{
		if (!Texture)
			return;

		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		//! A frame in flight may still read the texture: the pixels go to a new one, unless it was
		//! made after the last frame went to the queue; a view writes its layer in queue order
		if (!ViewOf && DrawnAt && *Frames - DrawnAt < METAL_FRAMES_IN_FLIGHT && MadeAt < *Commits)
		{
			MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(
					Texture->pixelFormat(), Size.Width, Size.Height, HasMipMaps);
			desc->setUsage(Texture->usage());
			desc->setStorageMode(Texture->storageMode());
			//! Without memory the old texture stays and these pixels are dropped
			const NS::SharedPtr<MTL::Texture> fresh = newTexture(Texture->device(), desc, Heaps);
			if (!fresh)
			{
				reportFailure("newTexture for new pixels");
				return;
			}
			Texture = fresh;
			DrawnAt = 0;
			MadeAt = *Commits;
		}
		const MTL::Region region = MTL::Region::Make2D(0, 0, Size.Width, Size.Height);
		if (Texture->storageMode() != MTL::StorageModePrivate && !ViewOf)
			Texture->replaceRegion(region, 0, pixels, Pitch);
		else
		{
			//! Queued now, so ahead of the frame and of the levels built from it
			const NS::SharedPtr<MTL::Buffer> staged = NS::TransferPtr(
					Queue->device()->newBuffer(pixels, Pitch * Size.Height,
					MTL::ResourceStorageModeShared));
			if (!staged)
			{
				reportFailure("newBuffer to upload a texture");
				return;
			}
			MTL::CommandBuffer* commands = Queue->commandBuffer();
			MTL::BlitCommandEncoder* blit = commands->blitCommandEncoder();
			blit->copyFromBuffer(staged.get(), 0, Pitch, Pitch * Size.Height, region.size,
					Texture.get(), 0, 0, region.origin);
			blit->endEncoding();
			commands->commit();
		}

		if (HasMipMaps && (Mipmaps->empty() || Mipmaps->back().get() != Texture.get()))
			Mipmaps->push_back(Texture);
	}

	NS::SharedPtr<MTL::Texture> Texture;
	//! The driver's frame counter and the frames it put on the queue; how many were there when the
	//! texture was made, and the frame that last drew it
	const u64* Frames = nullptr;
	const u64* Commits = nullptr;
	u64 MadeAt = 0;
	mutable u64 DrawnAt = 0;
	//! Where the texture waits for its levels, if it has them
	SMetalMipmaps* Mipmaps = nullptr;
	//! The driver's queue, which also fills and reads a texture the processor can't see
	MTL::CommandQueue* Queue = nullptr;
	//! The driver's waiting textures
	std::vector<CMetalTexture*>* Unmade = nullptr;
	//! The driver's texture heaps, none for a render target; the driver frees the empty ones
	SMetalHeaps* Heaps = nullptr;
	//! False for a 32 bit float target on a GPU that can't filter it
	bool Filterable = true;
	//! More than one for an array
	u32 Layers = 1;
};


class CMetalRenderTarget : public CDriverRenderTarget
{
public:
	CMetalRenderTarget(const core::dimension2d<u32>& size) : CDriverRenderTarget(EDT_METAL),
		Size(size) {}

	~CMetalRenderTarget() IRR_OVERRIDE { setTextures(nullptr, 0, nullptr, nullptr, 0); }

	const core::dimension2d<u32>& getSize() const { return Size; }

	MTL::Texture* color() const
	{ return Textures.size() ? static_cast<CMetalTexture*>(Textures[0])->handle() : nullptr; }

	MTL::Texture* depth() const
	{ return DepthStencil ? static_cast<CMetalTexture*>(DepthStencil)->handle() : nullptr; }

private:
	void changed() IRR_OVERRIDE
	{
		if (texture())
			Size = texture()->getSize();
	}

	core::dimension2d<u32> Size;
};


//! Memory of the mesh buffers: pools in arena ranges, a buffer per unshared mesh
struct SMetalMeshStore : CDriverArenas<SMetalMeshStore, NS::SharedPtr<MTL::Buffer> >
{
	static constexpr u32 Frames = METAL_FRAMES_IN_FLIGHT;
	static constexpr u32 RingBytes = METAL_RING_BYTES;
	static constexpr u32 Ring2DBytes = METAL_RING_2D_BYTES;

	//! Frames in flight keep the buffer: their command buffers hold what they use
	void retire(SHandle& buffer);

	void written(const SRange& range, u32 at, u32 bytes);
	bool makeArena(SHandle& buffer, u8*& mapped, u32 bytes);
	bool fillOwn(SHandle& buffer, u64 drawnAt, const void* data, u32 bytes);
	//! A ring block, none for the rest of a frame in which one was refused
	bool map(SHandle& buffer, u8*& mapped, u32 bytes);

	CMetalDriver::SImpl* Impl = nullptr;
};


//! A pass's attachments and clears
static MTL::RenderPassDescriptor* describePass(MTL::Texture* image, MTL::Texture* depthTexture,
		bool clearColor, SColor color, f32 depth)
{
	MTL::RenderPassDescriptor* pass = MTL::RenderPassDescriptor::renderPassDescriptor();
	pass->colorAttachments()->object(0)->setTexture(image);
	pass->depthAttachment()->setTexture(depthTexture);
	pass->colorAttachments()->object(0)->setLoadAction(clearColor ?
			MTL::LoadActionClear : MTL::LoadActionLoad);
	pass->colorAttachments()->object(0)->setStoreAction(MTL::StoreActionStore);
	pass->colorAttachments()->object(0)->setClearColor(MTL::ClearColor::Make(color.getRed() / 255.0,
			color.getGreen() / 255.0, color.getBlue() / 255.0, color.getAlpha() / 255.0));
	//! Depth is always cleared: memoryless has nothing to load
	pass->depthAttachment()->setLoadAction(MTL::LoadActionClear);
	pass->depthAttachment()->setStoreAction(MTL::StoreActionDontCare);
	pass->depthAttachment()->setClearDepth((double)depth);
	return pass;
}


//! A pass's encoder. A screen pass is recorded and encoded as the frame ends: the drawable is
//! then taken only for the frame's last moments, as MoltenVK takes it
class SMetalEncoder
{
public:
	SMetalEncoder* operator->() { return this; }
	explicit operator bool() const { return Real || Recording; }

	void open(MTL::RenderCommandEncoder* real)
	{
		Real = NS::RetainPtr(real);
		Slots = SSlots();
	}

	void record(bool clearColor, SColor color, f32 depth)
	{
		Recording = true;
		Slots = SSlots();
		put(OpPass, clearColor, color.color, depth);
	}

	//! Screen passes recorded and not encoded yet
	bool waiting() const { return Used != 0; }

	//! Keeps a buffer the screen passes recorded may draw from until they are encoded
	void keep(NS::Object* object)
	{
		if (object && waiting())
			Held.push_back(NS::RetainPtr(object));
	}

	void reset()
	{
		Real.reset();
		Recording = false;
	}

	void drop()
	{
		Used = 0;
		Held.clear();
		std::fill(std::begin(Seen), std::end(Seen), nullptr);
		Recording = false;
	}

	void endEncoding()
	{
		if (Real)
			return Real->endEncoding();
		put(OpEnd);
	}

	void setRenderPipelineState(MTL::RenderPipelineState* state)
	{
		if (Real)
			return Real->setRenderPipelineState(state);
		put(OpPipeline, hold(state));
	}

	void setDepthStencilState(MTL::DepthStencilState* state)
	{
		if (Real)
			return Real->setDepthStencilState(state);
		put(OpDepth, hold(state));
	}

	void setCullMode(MTL::CullMode mode)
	{
		if (Real)
			return Real->setCullMode(mode);
		put(OpCull, mode);
	}

	void setTriangleFillMode(MTL::TriangleFillMode mode)
	{
		if (Real)
			return Real->setTriangleFillMode(mode);
		put(OpFill, mode);
	}

	void setFrontFacingWinding(MTL::Winding winding)
	{
		if (Real)
			return Real->setFrontFacingWinding(winding);
		put(OpWinding, winding);
	}

	void setDepthBias(f32 bias, f32 slope, f32 clamp)
	{
		if (Real)
			return Real->setDepthBias(bias, slope, clamp);
		put(OpBias, bias, slope, clamp);
	}

	void setViewport(MTL::Viewport viewport)
	{
		if (Real)
			return Real->setViewport(viewport);
		put(OpViewport, viewport);
	}

	void setScissorRect(MTL::ScissorRect rect)
	{
		if (Real)
			return Real->setScissorRect(rect);
		put(OpScissor, rect);
	}

	void setVertexBuffer(MTL::Buffer* buffer, NS::UInteger offset, NS::UInteger index)
	{
		if (Real)
			return Real->setVertexBuffer(buffer, offset, index);
		put(OpVertexBuffer, buffer, (u32)offset, (u32)index);
	}

	void setVertexBufferOffset(NS::UInteger offset, NS::UInteger index)
	{
		if (Real)
			return Real->setVertexBufferOffset(offset, index);
		put(OpVertexOffset, (u32)offset, (u32)index);
	}

	void setVertexBytes(const void* bytes, NS::UInteger length, NS::UInteger index)
	{
		if (Real)
			return Real->setVertexBytes(bytes, length, index);
		putBytes(OpVertexBytes, bytes, length, index);
	}

	void setFragmentBytes(const void* bytes, NS::UInteger length, NS::UInteger index)
	{
		if (Real)
			return Real->setFragmentBytes(bytes, length, index);
		putBytes(OpFragmentBytes, bytes, length, index);
	}

	void setVertexTexture(MTL::Texture* texture, NS::UInteger index)
	{
		if (!changed(Slots.Textures[0], texture, index))
			return;
		if (Real)
			return Real->setVertexTexture(texture, index);
		put(OpVertexTexture, hold(texture), index);
	}

	void setFragmentTexture(MTL::Texture* texture, NS::UInteger index)
	{
		if (!changed(Slots.Textures[1], texture, index))
			return;
		if (Real)
			return Real->setFragmentTexture(texture, index);
		put(OpFragmentTexture, hold(texture), index);
	}

	void setVertexSamplerState(MTL::SamplerState* sampler, NS::UInteger index)
	{
		if (!changed(Slots.Samplers[0], sampler, index))
			return;
		if (Real)
			return Real->setVertexSamplerState(sampler, index);
		put(OpVertexSampler, hold(sampler), index);
	}

	void setFragmentSamplerState(MTL::SamplerState* sampler, NS::UInteger index)
	{
		if (!changed(Slots.Samplers[1], sampler, index))
			return;
		if (Real)
			return Real->setFragmentSamplerState(sampler, index);
		put(OpFragmentSampler, hold(sampler), index);
	}

	void drawPrimitives(MTL::PrimitiveType type, NS::UInteger start, NS::UInteger count)
	{
		if (Real)
			return Real->drawPrimitives(type, start, count);
		put(OpDraw, type, start, count);
	}

	void drawIndexedPrimitives(MTL::PrimitiveType type, NS::UInteger count, MTL::IndexType indexType,
			MTL::Buffer* indices, NS::UInteger offset)
	{
		drawIndexedPrimitives(type, count, indexType, indices, offset, 1, 0, 0);
	}

	void drawIndexedPrimitives(MTL::PrimitiveType type, NS::UInteger count, MTL::IndexType indexType,
			MTL::Buffer* indices, NS::UInteger offset, NS::UInteger instances, NS::Integer baseVertex,
			NS::UInteger baseInstance)
	{
		if (Real)
			return baseVertex || baseInstance || instances != 1 ?
					Real->drawIndexedPrimitives(type, count, indexType, indices, offset, instances,
					baseVertex, baseInstance) :
					Real->drawIndexedPrimitives(type, count, indexType, indices, offset);
		put(OpDrawIndexed, (u8)type, (u32)count, (u8)indexType, indices, (u32)offset,
				(u32)instances, (s32)baseVertex, (u32)baseInstance);
	}

	//! Encodes the recorded screen passes into the image
	void encode(MTL::CommandBuffer* commands, MTL::Texture* image, MTL::Texture* depthTexture)
	{
		MTL::RenderCommandEncoder* e = nullptr;
		const u8* at = Ops.data();
		const u8* const end = at + Used;
		while (at < end)
			switch (take<u8>(at))
			{
			case OpPass:
			{
				const bool clearColor = take<bool>(at);
				const SColor color(take<u32>(at));
				const f32 depth = take<f32>(at);
				e = commands->renderCommandEncoder(describePass(image, depthTexture, clearColor,
						color, depth));
				e->setLabel(MTLSTR("screen"));
				break;
			}
			case OpEnd:
				e->endEncoding();
				e = nullptr;
				break;
			case OpPipeline:
				e->setRenderPipelineState(take<MTL::RenderPipelineState*>(at));
				break;
			case OpDepth:
				e->setDepthStencilState(take<MTL::DepthStencilState*>(at));
				break;
			case OpCull:
				e->setCullMode(take<MTL::CullMode>(at));
				break;
			case OpFill:
				e->setTriangleFillMode(take<MTL::TriangleFillMode>(at));
				break;
			case OpWinding:
				e->setFrontFacingWinding(take<MTL::Winding>(at));
				break;
			case OpBias:
			{
				const f32 bias = take<f32>(at);
				const f32 slope = take<f32>(at);
				e->setDepthBias(bias, slope, take<f32>(at));
				break;
			}
			case OpViewport:
				e->setViewport(take<MTL::Viewport>(at));
				break;
			case OpScissor:
				e->setScissorRect(take<MTL::ScissorRect>(at));
				break;
			case OpVertexBuffer:
			{
				MTL::Buffer* buffer = take<MTL::Buffer*>(at);
				const u32 offset = take<u32>(at);
				e->setVertexBuffer(buffer, offset, take<u32>(at));
				break;
			}
			case OpVertexOffset:
			{
				const u32 offset = take<u32>(at);
				e->setVertexBufferOffset(offset, take<u32>(at));
				break;
			}
			case OpVertexBytes:
			case OpFragmentBytes:
			{
				const u8 op = at[-1];
				const u32 length = take<u32>(at);
				const u32 index = take<u32>(at);
				if (op == OpVertexBytes)
					e->setVertexBytes(at, length, index);
				else
					e->setFragmentBytes(at, length, index);
				at += length;
				break;
			}
			case OpVertexTexture:
			{
				MTL::Texture* texture = take<MTL::Texture*>(at);
				e->setVertexTexture(texture, take<NS::UInteger>(at));
				break;
			}
			case OpFragmentTexture:
			{
				MTL::Texture* texture = take<MTL::Texture*>(at);
				e->setFragmentTexture(texture, take<NS::UInteger>(at));
				break;
			}
			case OpVertexSampler:
			{
				MTL::SamplerState* sampler = take<MTL::SamplerState*>(at);
				e->setVertexSamplerState(sampler, take<NS::UInteger>(at));
				break;
			}
			case OpFragmentSampler:
			{
				MTL::SamplerState* sampler = take<MTL::SamplerState*>(at);
				e->setFragmentSamplerState(sampler, take<NS::UInteger>(at));
				break;
			}
			case OpDraw:
			{
				const MTL::PrimitiveType type = take<MTL::PrimitiveType>(at);
				const NS::UInteger start = take<NS::UInteger>(at);
				e->drawPrimitives(type, start, take<NS::UInteger>(at));
				break;
			}
			case OpDrawIndexed:
			{
				const auto type = (MTL::PrimitiveType)take<u8>(at);
				const u32 count = take<u32>(at);
				const auto indexType = (MTL::IndexType)take<u8>(at);
				MTL::Buffer* indices = take<MTL::Buffer*>(at);
				const u32 offset = take<u32>(at);
				const u32 instances = take<u32>(at);
				const s32 baseVertex = take<s32>(at);
				const u32 baseInstance = take<u32>(at);
				if (baseVertex || baseInstance || instances != 1)
					e->drawIndexedPrimitives(type, count, indexType, indices, offset, instances,
							baseVertex, baseInstance);
				else
					e->drawIndexedPrimitives(type, count, indexType, indices, offset);
				break;
			}
			}
		//! A pass the frame left open
		if (e)
			e->endEncoding();
		drop();
	}

private:
	enum : u8
	{
		OpPass, OpEnd, OpPipeline, OpDepth, OpCull, OpFill, OpWinding, OpBias, OpViewport,
		OpScissor, OpVertexBuffer, OpVertexOffset, OpVertexBytes, OpFragmentBytes,
		OpVertexTexture, OpFragmentTexture, OpVertexSampler, OpFragmentSampler, OpDraw,
		OpDrawIndexed
	};

	//! Room for bytes after the recorded ones; the memory stays for the next frames
	u8* space(size_t bytes)
	{
		if (Used + bytes > Ops.size())
			Ops.resize((Used + bytes) * 2);
		u8* to = Ops.data() + Used;
		Used += bytes;
		return to;
	}

	template <typename... T> void put(const T&... values)
	{
		u8* to = space((sizeof(T) + ...));
		((memcpy(to, &values, sizeof(T)), to += sizeof(T)), ...);
	}

	void putBytes(u8 op, const void* bytes, NS::UInteger length, NS::UInteger index)
	{
		put(op, (u32)length, (u32)index);
		memcpy(space(length), bytes, length);
	}

	template <typename T> static T take(const u8*& at)
	{
		T value;
		memcpy(&value, at, sizeof(T));
		at += sizeof(T);
		return value;
	}

	//! Whether a slot takes another texture or sampler; the slots past the marks always do
	template <typename T, size_t N> static bool changed(T* (&bound)[N], T* object,
			NS::UInteger index)
	{
		if (index >= N)
			return true;
		if (bound[index] == object)
			return false;
		bound[index] = object;
		return true;
	}

	//! Kept until encoded: the game may drop a texture or program before the frame ends; Seen
	//! skips most objects held already. Buffers live through the frame or are kept when retired
	template <typename T> T* hold(T* object)
	{
		NS::Object*& seen = Seen[std::hash<T*>()(object) % std::size(Seen)];
		if (object && seen != object)
		{
			Held.push_back(NS::RetainPtr<NS::Object>(object));
			seen = object;
		}
		return object;
	}

	NS::SharedPtr<MTL::RenderCommandEncoder> Real;
	bool Recording = false;
	//! Recorded bytes, Used of them in use
	std::vector<u8> Ops;
	size_t Used = 0;
	std::vector<NS::SharedPtr<NS::Object>> Held;
	NS::Object* Seen[127] = {};
	//! Textures and samplers bound in the open pass, vertex stage then fragment
	struct SSlots
	{
		MTL::Texture* Textures[2][16] = {};
		MTL::SamplerState* Samplers[2][16] = {};
	} Slots;
};


//! A program constant or texture, found by pipeline reflection
struct SMetalUniform
{
	core::stringc Name;
	u32 Index = 0;
	//! Bytes the function declares
	u32 Size = 0;
	u32 Offset = 0;
	bool Fragment = false;
	bool Texture = false;
	//! Next slot with the same name, -1 for none
	s32 Next = -1;
};


//! What the compiler's queue builds; outlives a wait given up on, which the compiler may still
//! answer
template <typename T>
struct SMetalBuilt
{
	dispatch_semaphore_t Done = dispatch_semaphore_create(0);
	T* Result = nullptr;
	MTL::RenderPipelineReflection* Reflection = nullptr;
	NS::Error* Error = nullptr;
	//! Whether the main thread saw it done
	bool Ready = false;

	~SMetalBuilt()
	{
		if (Result)
			Result->release();
		if (Reflection)
			Reflection->release();
		if (Error)
			Error->release();
		dispatch_release(Done);
	}
};
//! A stage's library, built from its MSL
using SMetalStage = SMetalBuilt<MTL::Library>;


struct SMetalShaderProgram
{
	core::stringc Name;
	//! Taken from the stages at first use
	NS::SharedPtr<MTL::Function> Vertex;
	NS::SharedPtr<MTL::Function> Fragment;
	std::shared_ptr<SMetalStage> VertexStage;
	std::shared_ptr<SMetalStage> FragmentStage;
	core::array<SMetalUniform> Uniforms;
	u32 ValueBytes = 0;
	//! Whether Uniforms were filled by reflection
	bool Reflected = false;
	//! By target format, blend, vertex type and colour mask, shared by every material of the
	//! program
	std::unordered_map<u64, NS::SharedPtr<MTL::RenderPipelineState>> Pipelines;
};


struct CMetalDriver::SImpl : SDriverFrames
{
	NS::SharedPtr<MTL::Device> Device;
	NS::SharedPtr<MTL::CommandQueue> Queue;
	NS::SharedPtr<CA::MetalLayer> Layer;

	std::shared_ptr<SMetalStage> DriverStages[3];
	//! Stages by their source, each built once
	std::unordered_map<std::string, std::shared_ptr<SMetalStage>> Stages;
	//! Vertex layouts of the driver's and the game's programs
	NS::SharedPtr<MTL::VertexDescriptor> Layouts[EVT_STANDARD_PACKED + 1];

	//! By target format, colour mask, blend, vType, alphaSource, texture and alpha test
	std::unordered_map<u64, NS::SharedPtr<MTL::RenderPipelineState>> Pipelines;
	//! The game's function constants of the precompiled programs, from 16, and their values
	struct SGameConstant
	{
		u32 Bits;
		u32 Type;
	};
	core::array<SGameConstant> GameConstants;
	NS::SharedPtr<MTL::FunctionConstantValues> GameConstantValues;
	//! Colour format of the open pass
	MTL::PixelFormat TargetFormat = MTL::PixelFormatBGRA8Unorm;

	//! A sampler per set of layer settings in use
	std::unordered_map<u32, NS::SharedPtr<MTL::SamplerState>> Samplers;
	//! Bound for a program's layer with no texture
	NS::SharedPtr<MTL::Texture> Black;

	//! Apple GPU: 16 bit textures and memoryless depth
	bool PackedTextures = false;

	NS::SharedPtr<MTL::RenderPipelineState> DepthQuad;
	//! By comparison function and depth write
	NS::SharedPtr<MTL::DepthStencilState> DepthStates[ECFN_NEVER + 1][2];

	NS::SharedPtr<MTL::Texture> Depth;

	NS::SharedPtr<MTL::CommandBuffer> Commands;
	SMetalEncoder Encoder;
	//! A pass of the frame went to a render target, so the frame has more than its screen
	bool Drawn = false;
	//! A screen pass found no drawable: the frame shows nothing, its target passes still run
	bool ScreenDropped = false;
	//! The frame's target passes, sent ahead of its screen, which counts them when done
	NS::SharedPtr<MTL::CommandBuffer> Ahead;
	NS::SharedPtr<CA::MetalDrawable> Drawable;
#if defined(_IRR_OSX_PLATFORM_)
	//! Hands out the drawables while the display paces frames
	NS::SharedPtr<NS::Object> DisplayLink;
	//! Frames left until the paused link is invalidated, 0 while it paces
	u32 LinkRetiring = 0;
#endif

#if 0
	//! Last presented frame, for screenshots
	NS::SharedPtr<MTL::Texture> Presented;
	bool Readable = false;
	NS::SharedPtr<MTL::CommandBuffer> Submitted;
#endif

	//! Per-frame autorelease pool; the game loop has none
	NS::SharedPtr<NS::AutoreleasePool> Pool;

	using SMeshes = CDriverMeshBuffers<SMetalMeshStore, SHWBufferLink>;
	SMeshes Meshes;
	CDriverRing<SMetalMeshStore> Ring;

	u64 Commits = 0;
	//! Textures that found no memory; they try again each frame
	std::vector<CMetalTexture*> Unmade;
	SMetalHeaps TextureHeaps;
	//! Heaps of the textures that may become views of array layers (ETCF_ARRAY_LAYER)
	SMetalHeaps LayerHeaps;
	//! Frame whose ring or mesh memory was refused; it asks no more
	u64 RingRefused = ~0ull, MeshRefused = ~0ull;
	SMetalMipmaps Mipmaps;

	//! Frame whose arena memory was refused; it asks no more
	u64 ArenaRefused = ~0ull;
	//! Whether draws may start at a vertex of the bound buffer
	bool BaseVertex = false;
	//! A9 and A10 encode a screen pass at once: encoding it at the frame's end costs them 15 % CPU
	bool ScreenAtOnce = false;

	u32 RingIndex = 0;
	dispatch_semaphore_t Frames = nullptr;

	//! Whether a frame holds a slot in flight
	bool Started = false;

	//! A pass asked for and not open yet: the first draw opens it, and one nothing draws in only
	//! clears
	struct SPassStart
	{
		bool ClearColor;
		SColor Color;
		f32 Depth;
	};
	std::optional<SPassStart> Pending;
	//! The screen's clear while no screen pass has opened since it was asked for
	std::optional<SPassStart> ScreenClear;

	MTL::RenderPipelineState* BoundPipeline = nullptr;
	//! Renderer whose constants the encoder holds
	CMetalShaderRenderer* BoundConstants = nullptr;
	MTL::DepthStencilState* BoundDepth = nullptr;
	MTL::Texture* BoundTexture = nullptr;
	MTL::SamplerState* BoundSampler = nullptr;
	MTL::Buffer* BoundVertices = nullptr;
	u32 BoundVertexOffset = 0;

	//! Whether the 2D matrices and empty fog are bound
	bool TwoDStanding = false;
	MTL::ScissorRect BoundScissor = { 0, 0, 0, 0 };
	MTL::Viewport BoundViewport = { 0, 0, 0, 0, 0, 0 };

	//! GPU time of the last finished frame, at each of the last good frames and of the frame
	//! that began a run of failures
	std::atomic<u32> GpuMicros{0};
	std::atomic<u32> GpuMicrosAt[DRIVER_RECENT_FRAMES] = {};
	std::atomic<u32> GpuFailedMicros{0};
	//! MTLCommandBufferError of a failed frame, logged on the main thread
	std::atomic<s32> GpuError{0};
	//! Its passes that did not complete, and those of the last failure logged
	std::mutex GpuPassesLock;
	std::string GpuPasses;
	std::string LoggedPasses;

	//! Keeps what failed commands tell for the main thread, the first failure until it is logged
	void noteFailure(MTL::CommandBuffer* buffer)
	{
		const s32 error = buffer->error() ? (s32)buffer->error()->code() : -1;
		const std::string passes = failedPasses(buffer);
		std::lock_guard<std::mutex> lock(GpuPassesLock);
		if (GpuError.load(std::memory_order_relaxed))
			return;
		GpuError.store(error, std::memory_order_relaxed);
		GpuPasses = passes;
	}

	//! The failure noted since the last frame, 0 without one
	s32 takeFailure()
	{
		std::lock_guard<std::mutex> lock(GpuPassesLock);
		const s32 error = GpuError.exchange(0, std::memory_order_relaxed);
		if (error)
			LoggedPasses = std::move(GpuPasses);
		GpuPasses.clear();
		return error;
	}
	//! Real time since which frames keep failing on the GPU, until one finishes or 1 s passes
	//! without a failure; 5 s of it is taken as a lost device, which nothing draws on again
	std::atomic<u32> GpuFailingSince{0};
	std::atomic<u32> GpuFailedAt{0};
	//! Waits for a frame slot that ran out in a row; 2 take the device as lost
	u32 SlotTimeouts = 0;
	//! Pipelines and stages built and mesh bytes copied, in all and at each of the last frames;
	//! of the copied bytes, those of buffers copied again and those moved between pools
	u32 PipelinesMade = 0;
	u32 StagesBuilt = 0;
	u64 Copied = 0;
	u32 PipelinesAt[DRIVER_RECENT_FRAMES] = {};
	u32 StagesAt[DRIVER_RECENT_FRAMES] = {};
	u64 CopiedAt[DRIVER_RECENT_FRAMES] = {};
	u64 AgainAt[DRIVER_RECENT_FRAMES] = {};
	u64 MovedAt[DRIVER_RECENT_FRAMES] = {};

	std::optional<MTL::CullMode> BoundCull;
	std::optional<MTL::TriangleFillMode> BoundFill;
	//! Depth bias and slope scale
	std::optional<std::pair<f32, f32>> BoundBias;
	std::optional<SDriverFog> Fog;

	//! Slots whose pipeline the device refused, so it is not asked again
	std::vector<const void*> Broken;

	//! Updates a bind mark, true on change; marks cover slot 0 only
	template <class T, class V>
	static bool changed(T& mark, V value)
	{
		if (mark == value)
			return false;
		mark = value;
		return true;
	}

	void bindPipeline(MTL::RenderPipelineState* state)
	{
		if (changed(BoundPipeline, state))
			Encoder->setRenderPipelineState(state);
	}

	void bindTexture(MTL::Texture* texture)
	{
		//! An empty texture reads as opaque black, as an incomplete one in OpenGL
		if (!texture)
			texture = Black.get();
		if (changed(BoundTexture, texture))
			Encoder->setFragmentTexture(texture, (NS::UInteger)0);
	}

	void bindSampler(MTL::SamplerState* sampler)
	{
		if (changed(BoundSampler, sampler))
			Encoder->setFragmentSamplerState(sampler, (NS::UInteger)0);
	}

	void bindDepth(MTL::DepthStencilState* state)
	{
		if (changed(BoundDepth, state))
			Encoder->setDepthStencilState(state);
	}

	void bindCull(MTL::CullMode mode)
	{
		if (changed(BoundCull, mode))
			Encoder->setCullMode(mode);
	}

	void bindFill(MTL::TriangleFillMode mode)
	{
		if (changed(BoundFill, mode))
			Encoder->setTriangleFillMode(mode);
	}

	void bindDepthBias(f32 bias, f32 slope)
	{
		if (changed(BoundBias, std::make_pair(bias, slope)))
			Encoder->setDepthBias(bias, slope, 0.0f);
	}

	//! The indices of DRIVER_QUAD_ORDER_QUADS quads, for 2D batches and meshes of quads
	NS::SharedPtr<MTL::Buffer> QuadOrder;

	void forgetBindings()
	{
		//! Marks only, never dereferenced
		BoundPipeline = nullptr; BoundDepth = nullptr; BoundTexture = nullptr;
		BoundSampler = nullptr; BoundVertices = nullptr;
		BoundCull.reset(); BoundFill.reset(); Fog.reset(); TwoDStanding = false;
		BoundBias.reset();
		BoundScissor.x = BoundScissor.y = BoundScissor.width = BoundScissor.height = 0;
		BoundViewport = MTL::Viewport{ 0, 0, 0, 0, 0, 0 };
		BoundConstants = nullptr;
	}

	~SImpl()
	{
		if (Frames)
			dispatch_release(Frames);
		Meshes.Store.drop(true);
	}
};


//! Metal's write mask bits run in reverse of the colour planes
static MTL::ColorWriteMask writeMaskFor(u32 planes)
{
	MTL::ColorWriteMask mask = MTL::ColorWriteMaskNone;
	if (planes & ECP_RED)   mask |= MTL::ColorWriteMaskRed;
	if (planes & ECP_GREEN) mask |= MTL::ColorWriteMaskGreen;
	if (planes & ECP_BLUE)  mask |= MTL::ColorWriteMaskBlue;
	if (planes & ECP_ALPHA) mask |= MTL::ColorWriteMaskAlpha;
	return mask;
}


//! Factors past EBF_SRC_ALPHA_SATURATE read as zero, as OpenGL's
static constexpr MTL::BlendFactor METAL_BLEND_FACTORS[16] = {
	MTL::BlendFactorZero,                     // EBF_ZERO
	MTL::BlendFactorOne,                      // EBF_ONE
	MTL::BlendFactorDestinationColor,         // EBF_DST_COLOR
	MTL::BlendFactorOneMinusDestinationColor, // EBF_ONE_MINUS_DST_COLOR
	MTL::BlendFactorSourceColor,              // EBF_SRC_COLOR
	MTL::BlendFactorOneMinusSourceColor,      // EBF_ONE_MINUS_SRC_COLOR
	MTL::BlendFactorSourceAlpha,              // EBF_SRC_ALPHA
	MTL::BlendFactorOneMinusSourceAlpha,      // EBF_ONE_MINUS_SRC_ALPHA
	MTL::BlendFactorDestinationAlpha,         // EBF_DST_ALPHA
	MTL::BlendFactorOneMinusDestinationAlpha, // EBF_ONE_MINUS_DST_ALPHA
	MTL::BlendFactorSourceAlphaSaturated,     // EBF_SRC_ALPHA_SATURATE
};


static NS::SharedPtr<MTL::RenderPipelineDescriptor> describePipeline(MTL::Function* vertex,
		MTL::Function* fragment, MTL::VertexDescriptor* layout, u32 blend, u32 planes,
		MTL::PixelFormat target = MTL::PixelFormatBGRA8Unorm)
{
	NS::SharedPtr<MTL::RenderPipelineDescriptor> desc = NS::TransferPtr(
			MTL::RenderPipelineDescriptor::alloc()->init());
	desc->setVertexFunction(vertex);
	desc->setFragmentFunction(fragment);
	desc->setVertexDescriptor(layout);
	desc->setDepthAttachmentPixelFormat(MTL::PixelFormatDepth32Float);

	MTL::RenderPipelineColorAttachmentDescriptor* color = desc->colorAttachments()->object(0);
	color->setPixelFormat(target);
	color->setWriteMask(writeMaskFor(planes));
	if (blend)
	{
		const auto operation = (MTL::BlendOperation)DRIVER_BLEND_OPERATIONS[blend >> 16];
		color->setBlendingEnabled(true);
		color->setRgbBlendOperation(operation);
		color->setAlphaBlendOperation(operation);
		color->setSourceRGBBlendFactor(METAL_BLEND_FACTORS[blend >> 4 & 15]);
		color->setSourceAlphaBlendFactor(METAL_BLEND_FACTORS[blend >> 12 & 15]);
		color->setDestinationRGBBlendFactor(METAL_BLEND_FACTORS[blend & 15]);
		color->setDestinationAlphaBlendFactor(METAL_BLEND_FACTORS[blend >> 8 & 15]);
	}
	return desc;
}


//! What a lost device leaves to tell past driverLossReport: builds and copies of the recent
//! frames, the mesh buffers and their pools, GPU times and the memory the device holds
static std::string lossReport(CMetalDriver::SImpl* impl)
{
	const u32 then = (impl->FrameCounter + 1) % DRIVER_RECENT_FRAMES;
	u32 longest = 0;
	for (const std::atomic<u32>& micros : impl->GpuMicrosAt)
		longest = std::max(longest, micros.load(std::memory_order_relaxed));
	char text[448];
	snprintf(text, sizeof(text), ": %u of %u pipelines made, %u of %u stages built, %llu KB "
			"copied, %llu KB of it again and %llu KB between pools; %u mesh buffers, %u pools of "
			"%u MB, %u texture heaps; GPU up to %u ms in the last good frames, %u ms in the first "
			"failed one; memory %u MB",
			impl->PipelinesMade - impl->PipelinesAt[then], impl->PipelinesMade,
			impl->StagesBuilt - impl->StagesAt[then], impl->StagesBuilt,
			(unsigned long long)((impl->Copied - impl->CopiedAt[then]) >> 10),
			(unsigned long long)((impl->Meshes.CopiedAgain - impl->AgainAt[then]) >> 10),
			(unsigned long long)((impl->Meshes.Moved - impl->MovedAt[then]) >> 10),
			impl->Meshes.Links, (u32)impl->Meshes.Pools.size(),
			(u32)(impl->Meshes.pooledBytes() >> 20),
			(u32)(impl->TextureHeaps.size() + impl->LayerHeaps.size()), longest / 1000,
			impl->GpuFailedMicros.load(std::memory_order_relaxed) / 1000,
			(u32)(impl->Device->currentAllocatedSize() >> 20));
	return text;
}


static void loseDevice(CMetalDriver::SImpl* impl, const char* at)
{
	driverLoseDevice(*impl, "The Metal device was lost at", at,
			[impl] { return lossReport(impl); });
}


//! Waits up to the seconds the app is awake: a second that took far longer passed in the
//! background or asleep, where neither the GPU nor its compiler had to answer
static bool waitAwake(dispatch_semaphore_t done, int64_t seconds)
{
	for (int64_t awake = 0; awake < seconds;)
	{
		const u32 start = os::Timer::getRealTime();
		if (!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)))
			return true;
		awake += os::Timer::getRealTime() - start < 2000;
	}
	return false;
}


//! Waits for a build METAL_PIPELINE_SECONDS at most; a compiler that never answers takes the
//! device as lost
template <typename T>
static bool awaitBuilt(CMetalDriver::SImpl* impl, SMetalBuilt<T>& build, const c8* what)
{
	if (build.Ready)
		return true;
	if (!waitAwake(build.Done, METAL_PIPELINE_SECONDS))
	{
		char at[96];
		snprintf(at, sizeof(at), "%s its compiler did not build in %lld s", what,
				(long long)METAL_PIPELINE_SECONDS);
		loseDevice(impl, at);
		return false;
	}
	build.Ready = true;
	return true;
}


static bool brokenSlot(CMetalDriver::SImpl* impl, const void* slot)
{
	return std::find(impl->Broken.begin(), impl->Broken.end(), slot) != impl->Broken.end();
}


static void refuseSlot(CMetalDriver::SImpl* impl, const void* slot, core::stringc what,
		NS::Error* error)
{
	impl->Broken.push_back(slot);
	//! A lost device builds nothing, and the loss is reported on its own
	if (impl->Lost)
		return;
	what += ": ";
	what += error ? error->localizedDescription()->utf8String() : "no reason given";
	os::Printer::log("Could not build a Metal pipeline for", what.c_str(), ELL_ERROR);
}


//! Builds a pipeline on the compiler's queue and waits for it; error and reflection come
//! autoreleased
static NS::SharedPtr<MTL::RenderPipelineState> newPipeline(CMetalDriver::SImpl* impl,
		const MTL::RenderPipelineDescriptor* desc, NS::Error** error,
		MTL::RenderPipelineReflection** reflection = nullptr)
{
	*error = nullptr;
	if (impl->Lost)
		return {};

	const auto build = std::make_shared<SMetalBuilt<MTL::RenderPipelineState>>();
	impl->Device->newRenderPipelineState(desc, reflection ? MTL::PipelineOptionBindingInfo :
			MTL::PipelineOptionNone, [build](MTL::RenderPipelineState* state,
			MTL::RenderPipelineReflection* reflected, NS::Error* failure)
	{
		build->Result = state ? state->retain() : nullptr;
		build->Reflection = reflected ? reflected->retain() : nullptr;
		build->Error = failure ? failure->retain() : nullptr;
		dispatch_semaphore_signal(build->Done);
	});
	if (!awaitBuilt(impl, *build, "a pipeline"))
		return {};

	++impl->PipelinesMade;
	if (build->Error)
		*error = build->Error->retain()->autorelease();
	if (reflection && build->Reflection)
		*reflection = build->Reflection->retain()->autorelease();
	if (!build->Result)
		return {};
	return NS::RetainPtr(build->Result);
}


//! Starts building a stage from its MSL, once per source
static std::shared_ptr<SMetalStage> buildStage(CMetalDriver::SImpl* impl, const std::string& source)
{
	std::shared_ptr<SMetalStage>& stage = impl->Stages[source];
	if (stage)
		return stage;

	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	stage = std::make_shared<SMetalStage>();
	++impl->StagesBuilt;
	const NS::SharedPtr<MTL::CompileOptions> options = NS::TransferPtr(
			MTL::CompileOptions::alloc()->init());
	options->setLanguageVersion(MTL::LanguageVersion2_1);
	const std::shared_ptr<SMetalStage> build = stage;
	impl->Device->newLibrary(NS::String::string(source.c_str(), NS::UTF8StringEncoding),
			options.get(), [build](MTL::Library* library, NS::Error* error)
	{
		build->Result = library ? library->retain() : nullptr;
		build->Error = error ? error->retain() : nullptr;
		dispatch_semaphore_signal(build->Done);
	});
	return stage;
}


//! The entry function of a stage, once its library is built
static NS::SharedPtr<MTL::Function> stageFunction(CMetalDriver::SImpl* impl, SMetalStage* stage,
		MTL::FunctionConstantValues* constants, NS::Error** error)
{
	*error = nullptr;
	if (!stage || impl->Lost || !awaitBuilt(impl, *stage, "a shader library"))
		return {};
	if (!stage->Result)
	{
		*error = stage->Error;
		return {};
	}

	const NS::Array* names = stage->Result->functionNames();
	if (!names || !names->count())
		return {};
	const NS::String* name = static_cast<const NS::String*>(names->object(0));
	return NS::TransferPtr(constants ? stage->Result->newFunction(name, constants, error) :
			stage->Result->newFunction(name));
}


static std::shared_ptr<SMetalStage> openDriverStage(CMetalDriver::SImpl* impl, io::IFileSystem* fs,
		const io::path& folder, const c8* name)
{
	core::array<c8> bytes;
	if (!readWhole(fs, folder + name, bytes))
	{
		os::Printer::log("Could not read the Metal stage", (folder + name).c_str(), ELL_ERROR);
		return {};
	}
	return buildStage(impl, std::string(bytes.const_pointer(), bytes.size()));
}


//! The fixed pipeline for a state, built on first use
static MTL::RenderPipelineState* pipelineFor(CMetalDriver::SImpl* impl, bool textured,
		bool alphaTest, u32 blend, E_VERTEX_TYPE vType, u32 alphaSource = 0, u32 planes = ECP_ALL)
{
	if ((u32)vType > (u32)EVT_STANDARD_PACKED || blend >> 16 > (u32)EBO_MAX_ALPHA || alphaSource > 2)
		return nullptr;

	NS::SharedPtr<MTL::RenderPipelineState>& slot = impl->Pipelines
			[(u64)impl->TargetFormat << 32 | planes << 28 | blend << 8 | (u32)vType << 4 |
					alphaSource << 2 | (textured ? 2u : 0u) | (alphaTest ? 1u : 0u)];
	if (slot || brokenSlot(impl, &slot))
		return slot.get();

	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();

	const NS::SharedPtr<MTL::FunctionConstantValues> constants = NS::TransferPtr(
			MTL::FunctionConstantValues::alloc()->init());
	constants->setConstantValue(&textured, MTL::DataTypeBool, (NS::UInteger)0);
	constants->setConstantValue(&alphaTest, MTL::DataTypeBool, (NS::UInteger)1);
	constants->setConstantValue(&alphaSource, MTL::DataTypeInt, (NS::UInteger)3);

	NS::Error* failure = nullptr;
	const NS::SharedPtr<MTL::Function> fragment = stageFunction(impl,
			impl->DriverStages[1].get(), constants.get(), &failure);
	NS::SharedPtr<MTL::Function> vertex;
	if (fragment)
		vertex = stageFunction(impl, impl->DriverStages[0].get(), constants.get(), &failure);
	if (vertex)
	{
		const NS::SharedPtr<MTL::RenderPipelineDescriptor> desc = describePipeline(vertex.get(),
				fragment.get(), impl->Layouts[vType].get(), blend, planes, impl->TargetFormat);
		slot = newPipeline(impl, desc.get(), &failure);
	}

	if (!slot)
		refuseSlot(impl, &slot, "the fixed pipeline", failure);
	return slot.get();
}


//! filter false takes the nearest texels whatever the layer asks
static MTL::SamplerState* samplerFor(CMetalDriver::SImpl* impl, const SMaterialLayer& layer,
		bool mipmaps, bool filter = true)
{
	const SDriverSampler sampler(layer, mipmaps, !filter);
	const u32 key = sampler.key();
	if (const auto found = impl->Samplers.find(key); found != impl->Samplers.end())
		return found->second.get();

	const NS::SharedPtr<MTL::SamplerDescriptor> desc = NS::TransferPtr(
			MTL::SamplerDescriptor::alloc()->init());
	desc->setMinFilter(sampler.smooth() ? MTL::SamplerMinMagFilterLinear :
			MTL::SamplerMinMagFilterNearest);
	desc->setMagFilter(desc->minFilter());
	//! A material without mipmaps reads level 0 of any texture
	desc->setMipFilter(!mipmaps ? MTL::SamplerMipFilterNotMipmapped :
			sampler.Trilinear ? MTL::SamplerMipFilterLinear : MTL::SamplerMipFilterNearest);
	desc->setMaxAnisotropy(core::max_(sampler.Anisotropy, 1u));

	//! Repeat, or clamp to edge for any other mode
	desc->setSAddressMode(layer.TextureWrapU == ETC_REPEAT ?
			MTL::SamplerAddressModeRepeat : MTL::SamplerAddressModeClampToEdge);
	desc->setTAddressMode(layer.TextureWrapV == ETC_REPEAT ?
			MTL::SamplerAddressModeRepeat : MTL::SamplerAddressModeClampToEdge);

	const NS::SharedPtr<MTL::SamplerState> state = NS::TransferPtr(
			impl->Device->newSamplerState(desc.get()));
	if (!state)
		return nullptr;

	impl->Samplers[key] = state;
	return state.get();
}


CMetalDriver::CMetalDriver(const SIrrlichtCreationParameters& params, io::IFileSystem* io)
	: CDriverCommon(io, params.WindowSize), Impl(new SImpl())
{
	Impl->Meshes.Store.Impl = Impl;
	Impl->Ring.Store = &Impl->Meshes.Store;
	#ifdef _DEBUG
	setDebugName("CMetalDriver");
	#endif
}


CMetalDriver::~CMetalDriver()
{
	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	if (Impl->Started)
		endScene();

#if 0
	//! Waits for the last frame
	if (Impl->Submitted)
		Impl->Submitted->waitUntilCompleted();
#endif

	//! Waits out all frames, then restores the count libdispatch expects; frames a stopped GPU
	//! keeps leave the semaphore to leak, as releasing it below that count aborts
	if (Impl->Frames)
	{
		const dispatch_time_t until = Impl->Lost ? DISPATCH_TIME_NOW :
				dispatch_time(DISPATCH_TIME_NOW, METAL_SLOT_SECONDS * NSEC_PER_SEC);
		u32 back = 0;
		while (back < METAL_FRAMES_IN_FLIGHT && !dispatch_semaphore_wait(Impl->Frames, until))
			++back;
		for (u32 f = 0; f < back; ++f)
			dispatch_semaphore_signal(Impl->Frames);
		if (back < METAL_FRAMES_IN_FLIGHT)
			Impl->Frames = nullptr;
	}

	//! Freed before Impl, which mesh buffers refer to
	removeEveryHardwareBuffer();
	deleteMaterialRenders();
	deleteAllTextures();

	for (u32 i = 0; i < Programs.size(); ++i)
		delete Programs[i];

	delete Impl;
}


bool CMetalDriver::genericDriverInit(const SIrrlichtCreationParameters& params,
		CIrrDeviceSDL* device)
{
	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	Impl->Layer = NS::RetainPtr((CA::MetalLayer*)(device ? device->getDrawTarget() : nullptr));
	if (!Impl->Layer)
	{
		os::Printer::log("The device made no Metal layer to draw into", ELL_ERROR);
		return false;
	}
	SDLDevice = device;

	Impl->Device = NS::TransferPtr(MTL::CreateSystemDefaultDevice());
	if (!Impl->Device)
	{
		os::Printer::log("No Metal device on this machine", ELL_ERROR);
		return false;
	}

	Impl->Queue = NS::TransferPtr(Impl->Device->newCommandQueue());
	Impl->QuadOrder = NS::TransferPtr(Impl->Device->newBuffer(
			DRIVER_QUAD_ORDER_QUADS * 6 * sizeof(u16), lastingBufferStorage(Impl->Device.get())));
	if (Impl->QuadOrder)
	{
		fillQuadOrder((u16*)Impl->QuadOrder->contents());
		if (Impl->QuadOrder->storageMode() == MTL::StorageModeManaged)
			Impl->QuadOrder->didModifyRange(NS::Range::Make(0, Impl->QuadOrder->length()));
	}
	else
		reportFailure("newBuffer");
	Impl->Meshes.QuadOrder = Impl->QuadOrder.get() != nullptr;

	//! The simulator answers as an Apple GPU but takes neither 16 bit textures nor memoryless depth
	Impl->PackedTextures = Impl->Device->supportsFamily(MTL::GPUFamilyApple1) &&
			!TARGET_OS_SIMULATOR;
	Impl->BaseVertex = Impl->Device->supportsFamily(MTL::GPUFamilyApple3) ||
			Impl->Device->supportsFamily(MTL::GPUFamilyMac2);
	Impl->ScreenAtOnce = Impl->Device->supportsFamily(MTL::GPUFamilyApple1) &&
			!Impl->Device->supportsFamily(MTL::GPUFamilyApple4);
	Impl->Frames = dispatch_semaphore_create(METAL_FRAMES_IN_FLIGHT);

	Impl->Layer->setDevice(Impl->Device.get());
	Impl->Layer->setPixelFormat(MTL::PixelFormatBGRA8Unorm);
#if !defined(_IRR_IOS_PLATFORM_)
#if 0
	//! Lets screenshots read the drawable back
	Impl->Readable = true;
	Impl->Layer->setFramebufferOnly(false);
#endif
	//! iOS always syncs to the display
	Impl->Layer->setDisplaySyncEnabled(params.Vsync);
#endif

	NS::Error* error = nullptr;
	//! The driver's stages build while the rest starts
	for (u32 s = 0; s < 3; ++s)
		if (!(Impl->DriverStages[s] = openDriverStage(Impl, FileSystem, params.OGLES2ShaderPath,
				METAL_DRIVER_STAGES[s])))
			return false;

	//! Attribute offsets per vertex type; missing ones alias others
	static const struct { MTL::VertexFormat Format; u32 Offset[EVT_TANGENTS +
			1]; } attributes[EVA_COUNT] = {
		{ MTL::VertexFormatFloat3, { 0, 0, 0 } },                    // position
		{ MTL::VertexFormatFloat3, { 12, 12, 12 } },                 // normal
		//! Raw bytes; the shaders swizzle them to RGBA
		{ MTL::VertexFormatUChar4Normalized, { 24, 24, 24 } },       // colour
		{ MTL::VertexFormatFloat2, { 28, 28, 28 } },                 // texture coordinate
		{ MTL::VertexFormatFloat2, { 28, 36, 28 } },                 // second texture coordinate
		{ MTL::VertexFormatFloat3, { 12, 12, 36 } },                 // tangent
		{ MTL::VertexFormatFloat3, { 12, 12, 48 } },                 // binormal
	};
	for (u32 i = 0; i <= (u32)EVT_TANGENTS; ++i)
	{
		Impl->Layouts[i] = NS::TransferPtr(MTL::VertexDescriptor::alloc()->init());
		for (u32 a = 0; a < EVA_COUNT; ++a)
		{
			MTL::VertexAttributeDescriptor* attribute = Impl->Layouts[i]->attributes()->object(a);
			attribute->setFormat(attributes[a].Format);
			attribute->setOffset(attributes[a].Offset[i]);
			attribute->setBufferIndex(METAL_VERTEX_INDEX);
		}
		Impl->Layouts[i]->layouts()->object(METAL_VERTEX_INDEX)->setStride(
				getVertexPitchFromType((E_VERTEX_TYPE)i));
	}
	//! The packed standard vertex; missing attributes alias as above
	static const struct { MTL::VertexFormat Format; u32 Offset; } packed[EVA_COUNT] = {
		{ MTL::VertexFormatFloat3, 0 },
		{ MTL::VertexFormatChar4Normalized, 12 },
		{ MTL::VertexFormatUChar4Normalized, 16 },
		{ MTL::VertexFormatFloat2, 20 },
		{ MTL::VertexFormatFloat2, 20 },
		{ MTL::VertexFormatFloat3, 0 },
		{ MTL::VertexFormatFloat3, 0 },
	};
	Impl->Layouts[EVT_STANDARD_PACKED] = NS::TransferPtr(MTL::VertexDescriptor::alloc()->init());
	for (u32 a = 0; a < EVA_COUNT; ++a)
	{
		MTL::VertexAttributeDescriptor* attribute =
				Impl->Layouts[EVT_STANDARD_PACKED]->attributes()->object(a);
		attribute->setFormat(packed[a].Format);
		attribute->setOffset(packed[a].Offset);
		attribute->setBufferIndex(METAL_VERTEX_INDEX);
	}
	Impl->Layouts[EVT_STANDARD_PACKED]->layouts()->object(METAL_VERTEX_INDEX)->setStride(
			sizeof(S3DVertexPacked));

	MTL::TextureDescriptor* black = MTL::TextureDescriptor::texture2DDescriptor(
			MTL::PixelFormatBGRA8Unorm, 1, 1, false);
	black->setUsage(MTL::TextureUsageShaderRead);
	Impl->Black = NS::TransferPtr(Impl->Device->newTexture(black));
	if (!Impl->Black)
		return false;
	const u8 opaqueBlack[4] = { 0, 0, 0, 255 };
	Impl->Black->replaceRegion(MTL::Region::Make2D(0, 0, 1, 1), 0, opaqueBlack, 4);

	//! The first block of each ring comes before any texture, so 2D always has room
	Impl->Ring.open();

	if (!pipelineFor(Impl, false, false, 0, EVT_STANDARD))
		return false;

	//! Prebuilds the 2D, cut and blended pipelines
	pipelineFor(Impl, true, false, 0, EVT_STANDARD);
	pipelineFor(Impl, true, false, DRIVER_BLEND_ALPHA, EVT_STANDARD);
	pipelineFor(Impl, false, false, DRIVER_BLEND_ALPHA, EVT_STANDARD);
	pipelineFor(Impl, true, true, 0, EVT_STANDARD, 1);
	pipelineFor(Impl, true, true, DRIVER_BLEND_ALPHA, EVT_STANDARD, 1);
	pipelineFor(Impl, false, true, DRIVER_BLEND_ALPHA, EVT_STANDARD);

	const NS::SharedPtr<MTL::DepthStencilDescriptor> depth = NS::TransferPtr(
			MTL::DepthStencilDescriptor::alloc()->init());
	for (u32 i = 0; i <= (u32)ECFN_NEVER; ++i)
		for (u32 w = 0; w < 2; ++w)
		{
			depth->setDepthCompareFunction((MTL::CompareFunction)DRIVER_COMPARES[i]);
			depth->setDepthWriteEnabled(w ? true : false);
			Impl->DepthStates[i][w] = NS::TransferPtr(Impl->Device->newDepthStencilState(
					depth.get()));
		}

	const NS::SharedPtr<MTL::Function> depthVertex = stageFunction(Impl,
			Impl->DriverStages[2].get(), nullptr, &error);
	//! HD 4000 on macOS 10.15 writes no depth for a pipeline without a fragment function
	const NS::SharedPtr<MTL::Function> depthFragment = depthVertex ? stageFunction(Impl,
			buildStage(Impl, "fragment void fs_depth_ndc() {}").get(), nullptr, &error) :
			NS::SharedPtr<MTL::Function>();
	if (depthFragment)
	{
		const NS::SharedPtr<MTL::RenderPipelineDescriptor> clearPass = describePipeline(
				depthVertex.get(), depthFragment.get(), nullptr, 0, ECP_NONE);
		Impl->DepthQuad = newPipeline(Impl, clearPass.get(), &error);
	}
	if (!Impl->DepthQuad)
	{
		os::Printer::log("Could not build the Metal depth clear pipeline",
				error ? error->localizedDescription()->utf8String() : "", ELL_ERROR);
		return false;
	}

	updateDepthBuffer();

	Name = L"Metal ";
	Name += core::stringw(Impl->Device->name()->utf8String());

	//! Exposes the SDL window to the game
	ExposedData.OpenGLSDL.Window = device->getWindow();

	ActiveViewPort = ViewPort;

	os::Printer::log("Metal driver", core::stringc(Name.c_str()).c_str(), ELL_INFORMATION);
	return true;
}


void CMetalDriver::updateDepthBuffer()
{
	const CGSize size = Impl->Layer->drawableSize();
	if (size.width < 1 || size.height < 1)
		return;

	if (Impl->Depth && Impl->Depth->width() == (NS::UInteger)size.width &&
			Impl->Depth->height() == (NS::UInteger)size.height)
		return;

	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(
			MTL::PixelFormatDepth32Float, (NS::UInteger)size.width, (NS::UInteger)size.height,
			false);
	desc->setUsage(MTL::TextureUsageRenderTarget);
	//! Depth lives in tile memory only on Apple GPUs
	desc->setStorageMode(Impl->PackedTextures ?
			MTL::StorageModeMemoryless : MTL::StorageModePrivate);
	Impl->Depth = NS::TransferPtr(Impl->Device->newTexture(desc));
	if (!Impl->Depth)
		reportFailure("newTexture for depth");
	//! Events beginScene takes in may resize the layer after run(): the frame follows the layer
	const core::dimension2d<u32> drawn((u32)size.width, (u32)size.height);
	if (drawn != ScreenSize)
		OnResize(drawn);
}


//! Frees the texture heaps whose textures are all gone, the frames that read them done
static void trimHeaps(CMetalDriver::SImpl* impl)
{
	for (SMetalHeaps* heaps : { &impl->TextureHeaps, &impl->LayerHeaps })
		heaps->erase(std::remove_if(heaps->begin(), heaps->end(),
				[](const NS::SharedPtr<MTL::Heap>& heap) { return !heap->usedSize(); }),
				heaps->end());
}


//! Builds the levels of the textures uploaded since the last frame, ahead of all the frame's passes
static void buildMipmaps(CMetalDriver::SImpl* impl)
{
	if (impl->Mipmaps.empty())
		return;

	MTL::CommandBuffer* commands = impl->Queue->commandBuffer();
	MTL::BlitCommandEncoder* blit = commands->blitCommandEncoder();
	for (const NS::SharedPtr<MTL::Texture>& texture : impl->Mipmaps)
		blit->generateMipmaps(texture.get());
	blit->endEncoding();
	commands->commit();
	impl->Mipmaps.clear();
}


bool CMetalDriver::checkDriverReset()
{
	return Impl->Lost;
}


void CMetalDriver::OnBackground()
{
	Impl->WasAway = true;
	//! The GPU takes no new work in the background: what went to the queue gets scheduled now,
	//! as a buffer behind it is scheduled after it
	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	if (MTL::CommandBuffer* marker = Impl->Queue ? Impl->Queue->commandBuffer() : nullptr)
	{
		marker->commit();
		marker->waitUntilScheduled();
	}
}


bool CMetalDriver::beginScene(u16 clearFlag, SColor clearColor, f32 clearDepth, u8 clearStencil,
		const SExposedVideoData& videoData, core::rect<s32>* sourceRect)
{
	//! Closes a frame an exception left open
	if (Impl->Started)
		endScene();
	CNullDriver::beginScene(clearFlag, clearColor, clearDepth, clearStencil, videoData, sourceRect);

	if (Impl->Lost)
		return false;
	//! Nothing goes to the GPU while the app is inactive or away, as for Vulkan; a pause the
	//! system sent meanwhile reaches OnBackground
	if (!SDLDevice->waitForForeground())
		return false;
#if defined(_IRR_OSX_PLATFORM_)
	if (Impl->LinkRetiring && --Impl->LinkRetiring == 0)
		Impl->DisplayLink.reset();
#endif
	Impl->noteReturn();
	//! A slot that does not come back means a GPU that stopped
	if (!waitAwake(Impl->Frames, METAL_SLOT_SECONDS))
	{
		char at[64];
		if (++Impl->SlotTimeouts < 2)
		{
			snprintf(at, sizeof(at), "Metal waited %lld s for a frame in flight",
					(long long)METAL_SLOT_SECONDS);
			os::Printer::log(at, ELL_WARNING);
		}
		else
		{
			snprintf(at, sizeof(at), "frames the GPU did not finish in %lld s",
					(long long)METAL_SLOT_SECONDS * 2);
			loseDevice(Impl, at);
		}
		return false;
	}
	Impl->SlotTimeouts = 0;
	if (!Impl->Pool)
		Impl->Pool = newAutoreleasePool();
	Impl->Started = true;

	updateDepthBuffer();

	queuePass((clearFlag & ECBF_COLOR) != 0, clearColor, clearDepth);

	//! Next ring slot; its last frame is done after the wait
	Impl->RingIndex = (Impl->RingIndex + 1) % METAL_FRAMES_IN_FLIGHT;
	Impl->Meshes.advance(Impl->RingIndex, Impl->FrameCounter, HWBufferList);
	Impl->Ring.advance(Impl->RingIndex);
	trimHeaps(Impl);
	Impl->startFrame();
	Impl->PipelinesAt[Impl->FrameCounter % DRIVER_RECENT_FRAMES] = Impl->PipelinesMade;
	Impl->StagesAt[Impl->FrameCounter % DRIVER_RECENT_FRAMES] = Impl->StagesBuilt;
	Impl->CopiedAt[Impl->FrameCounter % DRIVER_RECENT_FRAMES] = Impl->Copied;
	Impl->AgainAt[Impl->FrameCounter % DRIVER_RECENT_FRAMES] = Impl->Meshes.CopiedAgain;
	Impl->MovedAt[Impl->FrameCounter % DRIVER_RECENT_FRAMES] = Impl->Meshes.Moved;
	//! Textures without memory try again, once a frame
	std::vector<CMetalTexture*>& unmade = Impl->Unmade;
	while (!unmade.empty() && unmade.front()->remake())
		unmade.erase(unmade.begin());
	return true;
}


bool CMetalDriver::beginEncoding(bool clearColor, SColor color, f32 depth)
{
	if (Impl->Encoder)
		return true;

	if (!Impl->Commands)
		Impl->Commands = NS::RetainPtr(newFrameCommands(Impl->Queue.get()));

	if (CurrentRenderTarget)
	{
		//! Screen passes recorded before keep their place ahead of this one
		if (Impl->Encoder.waiting() && !encodeScreen(false))
			Impl->Encoder.drop();
		const auto* texture = static_cast<const CMetalRenderTarget*>(CurrentRenderTarget);
		Impl->TargetFormat = texture->color() ? texture->color()->pixelFormat() :
				MTL::PixelFormatBGRA8Unorm;
		MTL::RenderCommandEncoder* pass = Impl->Commands->renderCommandEncoder(describePass(
				texture->color(), texture->depth(), clearColor, color, depth));
		//! Named by size in a GPU failure: the shadow map's is not the minimap's
		const MTL::Texture* image = texture->color() ? texture->color() : texture->depth();
		if (pass && image)
		{
			c8 label[32];
			snprintf(label, sizeof(label), "target %ux%u", (u32)image->width(),
					(u32)image->height());
			pass->setLabel(NS::String::string(label, NS::UTF8StringEncoding));
		}
		Impl->Encoder.open(pass);
		Impl->Drawn = true;
	}
	else
	{
		Impl->TargetFormat = MTL::PixelFormatBGRA8Unorm;
		if (Impl->ScreenAtOnce && !Impl->ScreenDropped && acquireDrawable())
			Impl->Encoder.open(Impl->Commands->renderCommandEncoder(describePass(
					Impl->Drawable->texture(), Impl->Depth.get(), clearColor, color, depth)));
		else
			Impl->Encoder.record(clearColor, color, depth);
	}
	Impl->forgetBindings();

	//! Irrlicht's front faces are clockwise
	Impl->Encoder->setFrontFacingWinding(MTL::WindingClockwise);
	applyViewPort(ActiveViewPort);
	return true;
}


void CMetalDriver::endEncoding()
{
	if (Impl->Encoder)
	{
		Impl->Encoder->endEncoding();
		Impl->Encoder.reset();
	}
}


//! Takes the drawable and encodes the recorded screen passes into it; at the frame's end the
//! frame's other passes go to the GPU first, so it draws them while the drawable is waited for
bool CMetalDriver::encodeScreen(bool last)
{
	if (last && Impl->Drawn)
		if (MTL::CommandBuffer* screen = newFrameCommands(Impl->Queue.get()))
		{
			buildMipmaps(Impl);
			Impl->Commands->commit();
			Impl->Ahead = std::move(Impl->Commands);
			Impl->Commands = NS::RetainPtr(screen);
		}
	if (Impl->ScreenDropped || !acquireDrawable())
	{
		Impl->ScreenDropped = true;
		return false;
	}
	Impl->Encoder.encode(Impl->Commands.get(), Impl->Drawable->texture(), Impl->Depth.get());
	return true;
}


bool CMetalDriver::acquireDrawable()
{
#if defined(_IRR_OSX_PLATFORM_)
	//! While a display link drives the layer, nextDrawable throws: a frame the link gives no
	//! drawable is skipped
	if (!Impl->Drawable && Impl->DisplayLink)
	{
		if (Impl->LinkRetiring)
			return false;
		Impl->Drawable = NS::TransferPtr(takeDisplayLinkDrawable(Impl->DisplayLink.get()));
		//! A drawable from before a resize does not fit the depth buffer
		const MTL::Texture* image = Impl->Drawable ? Impl->Drawable->texture() : nullptr;
		if (!image || !Impl->Depth || image->width() != Impl->Depth->width() ||
				image->height() != Impl->Depth->height())
		{
			Impl->Drawable.reset();
			return false;
		}
	}
#endif
	if (!Impl->Drawable)
	{
		//! nextDrawable aborts the app on a layer of no size or past the GPU limit, as while the
		//! window is not shown yet; the size may be NaN, hence the negated check
		const CGSize size = Impl->Layer->drawableSize();
		const double side = maxTextureSide(Impl->Device.get());
		if (!(size.width >= 1 && size.height >= 1 && size.width <= side && size.height <= side))
			return false;
		Impl->Drawable = NS::RetainPtr(Impl->Layer->nextDrawable());
		if (!Impl->Drawable)
		{
			reportFailure("nextDrawable");
			return false;
		}
	}
	return true;
}


void CMetalDriver::queuePass(bool clearColor, SColor color, f32 depth)
{
	Impl->Pending = SImpl::SPassStart{ clearColor, color, depth };
	//! Nothing has drawn on the screen since its clear was asked for, so the clear still holds
	if (!CurrentRenderTarget && !clearColor && Impl->ScreenClear)
		Impl->Pending = Impl->ScreenClear;
}


bool CMetalDriver::openPass()
{
	if (Impl->Encoder)
		return true;
	if (!Impl->Pending)
		return false;

	const SImpl::SPassStart start = *Impl->Pending;
	Impl->Pending.reset();
	if (!CurrentRenderTarget)
		Impl->ScreenClear.reset();
	return beginEncoding(start.ClearColor, start.Color, start.Depth);
}


void CMetalDriver::leavePass()
{
	if (Impl->Pending && Impl->Pending->ClearColor)
	{
		if (CurrentRenderTarget)
			openPass();
		else
			Impl->ScreenClear = Impl->Pending;
	}
	Impl->Pending.reset();
	endEncoding();
}


bool CMetalDriver::endScene()
{
	CNullDriver::endScene();
	//! A screen nothing drew on still shows its clear
	if (!CurrentRenderTarget && !Impl->Encoder && Impl->ScreenClear)
		Impl->Pending = Impl->ScreenClear;
	if (Impl->Pending && Impl->Pending->ClearColor)
		openPass();
	Impl->Pending.reset();
	Impl->ScreenClear.reset();
	endEncoding();

	//! Releases what a failed beginScene left
	if (!Impl->Started)
	{
		Impl->Encoder.drop();
		Impl->Commands.reset();
		Impl->Drawable.reset();
		return false;
	}
	if (Impl->Encoder.waiting() && !encodeScreen(true))
		Impl->Encoder.drop();
	Impl->Drawn = Impl->ScreenDropped = false;

	Impl->Started = false;
	//! A frame that drew nothing gives its slot back once the frames ahead of it are done
	if (!Impl->Commands)
	{
		SImpl* impl = Impl;
		if (MTL::CommandBuffer* empty = Impl->Queue->commandBuffer())
		{
			empty->addCompletedHandler(^(MTL::CommandBuffer*)
			{
				dispatch_semaphore_signal(impl->Frames);
			});
			empty->commit();
		}
		else
			dispatch_semaphore_signal(Impl->Frames);
		Impl->Pool.reset();
		return true;
	}

#if 0
	if (Impl->Drawable)
	{
		if (Impl->Readable)
			Impl->Presented = NS::RetainPtr(Impl->Drawable->texture());
		Impl->Commands->presentDrawable(Impl->Drawable.get());
	}
#endif
	//! While frames fail on the GPU the screen keeps the last good one: a failed frame would
	//! show what its drawable held frames ago
	if (Impl->Drawable && !Impl->GpuFailingSince.load(std::memory_order_relaxed))
		Impl->Commands->presentDrawable(Impl->Drawable.get());

	//! A frame lost on the GPU since the last one makes this one report failure, as on Vulkan
	bool lost = false;
	if (const s32 error = Impl->takeFailure())
		if (error != (s32)MTL::CommandBufferErrorNotPermitted)
		{
			lost = true;
			reportFailure(("a frame on the GPU, MTLCommandBufferError " + std::to_string(error) +
					Impl->LoggedPasses).c_str());
		}
	const u32 failingSince = Impl->GpuFailingSince.load(std::memory_order_relaxed);
	const u32 now = os::Timer::getRealTime();
	if (failingSince && now - failingSince >= 5000 &&
			now - Impl->GpuFailedAt.load(std::memory_order_relaxed) <= 1000)
		loseDevice(Impl, ("frames failing on the GPU for 5 s" + Impl->LoggedPasses).c_str());

	SImpl* impl = Impl;
	const u32 slot = Impl->FrameCounter % DRIVER_RECENT_FRAMES;
	//! The target passes sent ahead count in the frame's time and failures; the handler holds them
	MTL::CommandBuffer* ahead = Impl->Ahead.get();
	Impl->Ahead.detach();
	Impl->Commands->addCompletedHandler(^(MTL::CommandBuffer* screen)
	{
		u32 micros = 0;
		for (MTL::CommandBuffer* part : { ahead, screen })
		{
			if (!part)
				continue;
			const CFTimeInterval start = part->GPUStartTime();
			const CFTimeInterval spent = part->GPUEndTime() - start;
			if (start > 0.0 && spent > 0.0)
				micros += (u32)(spent * 1000000.0);
		}
		MTL::CommandBuffer* const buffer = ahead &&
				ahead->status() == MTL::CommandBufferStatusError ? ahead : screen;
		if (buffer->status() == MTL::CommandBufferStatusError)
		{
			const s32 error = buffer->error() ? (s32)buffer->error()->code() : -1;
			impl->noteFailure(buffer);
			//! A frame sent from the background fails by design; a failure after a pause, such as
			//! time away, starts the count again
			if (error != (s32)MTL::CommandBufferErrorNotPermitted)
			{
				const u32 at = os::Timer::getRealTime();
				const u32 last = impl->GpuFailedAt.exchange(at, std::memory_order_relaxed);
				if (!impl->GpuFailingSince.load(std::memory_order_relaxed) || at - last > 1000)
				{
					impl->GpuFailingSince.store(at, std::memory_order_relaxed);
					impl->GpuFailedMicros.store(micros, std::memory_order_relaxed);
				}
			}
		}
		else
		{
			impl->GpuFailingSince.store(0, std::memory_order_relaxed);
			impl->GpuMicrosAt[slot].store(micros, std::memory_order_relaxed);
		}
		if (micros)
			impl->GpuMicros.store(micros, std::memory_order_relaxed);
		if (ahead)
			ahead->release();
		dispatch_semaphore_signal(impl->Frames);
	});

	buildMipmaps(Impl);
	Impl->Commands->commit();
	++Impl->Commits;

#if 0
	//! Kept only where screenshots can read the frame back
	if (Impl->Readable)
		Impl->Submitted = std::move(Impl->Commands);
#endif
	Impl->Commands.reset();
	Impl->Drawable.reset();

	Impl->Pool.reset();
	return !lost;
}


//! A new buffer, none for the rest of a frame in which one was refused
static NS::SharedPtr<MTL::Buffer> newBufferUnlessRefused(CMetalDriver::SImpl* impl, u64& refused,
		u32 bytes, const void* data = nullptr,
		MTL::ResourceOptions options = MTL::ResourceStorageModeShared)
{
	if (refused == impl->FrameCounter)
		return {};
	NS::SharedPtr<MTL::Buffer> buffer = NS::TransferPtr(data ?
			impl->Device->newBuffer(data, bytes, options) :
			impl->Device->newBuffer(bytes, options));
	if (!buffer)
	{
		reportFailure("newBuffer");
		refused = impl->FrameCounter;
	}
	return buffer;
}


//! Copies into the frame's ring; returns buffer and offset, or none
static std::pair<NS::SharedPtr<MTL::Buffer>, u32> stageInto(CMetalDriver::SImpl* impl,
		const void* data, u32 bytes, bool twoD = false)
{
	if (bytes <= impl->Ring.room(twoD))
		return impl->Ring.stage(data, bytes, METAL_STAGE_ALIGNMENT, twoD);
	//! A draw over a block gets its own buffer, which the command buffer holds once the draw is
	//! encoded, a recorded draw's encoder until then
	NS::SharedPtr<MTL::Buffer> own = newBufferUnlessRefused(impl, impl->RingRefused, bytes, data);
	impl->Encoder.keep(own.get());
	return { own, 0 };
}


bool SMetalMeshStore::makeArena(SHandle& buffer, u8*& mapped, u32 bytes)
{
	buffer = newBufferUnlessRefused(Impl, Impl->ArenaRefused, bytes, nullptr,
			lastingBufferStorage(Impl->Device.get()));
	mapped = buffer ? (u8*)buffer->contents() : nullptr;
	return mapped != nullptr;
}


//! Writes in place, or into a new buffer if too small or in flight
bool SMetalMeshStore::fillOwn(SHandle& buffer, u64 drawnAt, const void* data, u32 bytes)
{
	const bool inFlight = drawnAt && Impl->FrameCounter - drawnAt < METAL_FRAMES_IN_FLIGHT;
	if (buffer && (buffer->length() < bytes || inFlight))
		retire(buffer);

	if (!buffer)
		buffer = newBufferUnlessRefused(Impl, Impl->MeshRefused, bytes);
	if (!buffer)
		return false;

	memcpy(buffer->contents(), data, bytes);
	Impl->Copied += bytes;
	return true;
}


void SMetalMeshStore::retire(SHandle& buffer)
{
	Impl->Encoder.keep(buffer.get());
	buffer.reset();
}


bool SMetalMeshStore::map(SHandle& buffer, u8*& mapped, u32 bytes)
{
	buffer = newBufferUnlessRefused(Impl, Impl->RingRefused, bytes);
	mapped = buffer ? (u8*)buffer->contents() : nullptr;
	return mapped != nullptr;
}


void SMetalMeshStore::written(const SRange& range, u32 at, u32 bytes)
{
	if (range.Arena->Buffer->storageMode() == MTL::StorageModeManaged)
		range.Arena->Buffer->didModifyRange(NS::Range::Make(range.Base + at, bytes));
	Impl->Copied += bytes;
}


//! A game program's renderer, which keeps its constant values
class CMetalShaderRenderer : public CDriverShaderRenderer<CMetalDriver, SMetalShaderProgram>
{
public:
	using CDriverShaderRenderer::CDriverShaderRenderer;

	bool bind(E_VERTEX_TYPE vType)
	{
		CMetalDriver::SImpl* impl = Driver->Impl;
		MTL::RenderPipelineState* state = pipelineFor(vType, Driver->Material.ColorMask);
		if (!state)
			return false;

		impl->bindPipeline(state);

		Values.resize(Program->ValueBytes);
		Stale.resize(Program->Uniforms.size(), 1);

		//! All constants go again after a program or encoder change
		const bool all = impl->BoundConstants != this;
		impl->BoundConstants = this;

		settleLayers();

		if (CallBack)
			CallBack->OnSetConstants(this, UserData);

		for (u32 i = 0; i < Program->Uniforms.size(); ++i)
		{
			const SMetalUniform& u = Program->Uniforms[i];
			if (!u.Texture)
			{
				if (!u.Size || (!all && !Stale[i]))
					continue;
				const u8* value = Values.data() + u.Offset;
				if (u.Fragment)
					impl->Encoder->setFragmentBytes(value, u.Size, u.Index);
				else
					impl->Encoder->setVertexBytes(value, u.Size, u.Index);
				Stale[i] = 0;
				continue;
			}

			if (Layers[i] < 0 || (u32)Layers[i] >= MATERIAL_MAX_TEXTURES)
				continue;
			CMetalTexture* texture =
					static_cast<CMetalTexture*>(Driver->Material.getTexture((u32)Layers[i]));
			MTL::Texture* handle = texture ? texture->drawn() : nullptr;

			MTL::SamplerState* sampler =
					samplerFor(impl, Driver->Material.TextureLayer[(u32)Layers[i]],
					Driver->Material.UseMipMaps, !texture || texture->filterable());

			//! Only the fragment slot 0 has a bind mark
			if (!u.Fragment)
			{
				impl->Encoder->setVertexTexture(handle ? handle : impl->Black.get(), u.Index);
				impl->Encoder->setVertexSamplerState(sampler, u.Index);
			}
			else if (u.Index == 0)
			{
				impl->bindTexture(handle);
				impl->bindSampler(sampler);
			}
			else
			{
				impl->Encoder->setFragmentTexture(handle ? handle : impl->Black.get(), u.Index);
				impl->Encoder->setFragmentSamplerState(sampler, u.Index);
			}
		}
		return true;
	}

	//! The pipeline for a vertex type and colour mask in the open pass, built on first use; the
	//! first build also reflects the program
	MTL::RenderPipelineState* pipelineFor(E_VERTEX_TYPE vType, u32 planes = ECP_ALL)
	{
		CMetalDriver::SImpl* impl = Driver->Impl;
		if ((u32)vType > (u32)EVT_STANDARD_PACKED)
			return nullptr;
		//! The material's min takes over any factors, as on OpenGL
		const u32 blend = Driver->Material.BlendOperation == EBO_MIN ?
				(u32)EBO_MIN << 16 | (Blend & 0xFFFF) : Blend;
		NS::SharedPtr<MTL::RenderPipelineState>& slot = Program->Pipelines[
				(u64)impl->TargetFormat << 32 | blend << 8 | (u32)vType << 4 | planes];
		if (slot || brokenSlot(impl, &slot))
			return slot.get();

		const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
		NS::Error* error = nullptr;
		if (!Program->Vertex)
			Program->Vertex = stageFunction(impl, Program->VertexStage.get(),
					impl->GameConstantValues.get(), &error);
		if (Program->Vertex && !Program->Fragment)
			Program->Fragment = stageFunction(impl, Program->FragmentStage.get(),
					impl->GameConstantValues.get(), &error);
		if (!Program->Vertex || !Program->Fragment)
		{
			refuseSlot(impl, &slot, programName(), error);
			return nullptr;
		}

		const NS::SharedPtr<MTL::RenderPipelineDescriptor> desc = describePipeline(
				Program->Vertex.get(), Program->Fragment.get(), impl->Layouts[vType].get(), blend,
				planes, impl->TargetFormat);
		MTL::RenderPipelineReflection* reflection = nullptr;
		slot = newPipeline(impl, desc.get(), &error, Program->Reflected ? nullptr : &reflection);
		if (!slot)
			refuseSlot(impl, &slot, programName(), error);
		else if (reflection)
			takeReflection(reflection);
		return slot.get();
	}

private:

	void takeReflection(const MTL::RenderPipelineReflection* reflection)
	{
		//! Arguments became bindings in macOS 13 and iOS 16; an entry of either answers the same
		//! selectors
		if (__builtin_available(macOS 13.0, iOS 16.0, *))
		{
			record(reflection->vertexBindings(), false);
			record(reflection->fragmentBindings(), true);
		}
		else
		{
			record(reflection->vertexArguments(), false);
			record(reflection->fragmentArguments(), true);
		}
		Program->Reflected = true;
	}

	//! Every constant a stage declares is sent: iOS 16.7 marks none of them as read
	void record(const NS::Array* bindings, bool fragment)
	{
		if (!bindings)
			return;

		for (NS::UInteger a = 0; a < bindings->count(); ++a)
		{
			const auto* binding = static_cast<const MTL::Binding*>(bindings->object(a));
			const bool buffer = binding->type() == MTL::BindingTypeBuffer;
			if (!buffer && binding->type() != MTL::BindingTypeTexture)
				continue;
			//! Skips the driver's vertex buffer slot
			if (buffer && !fragment && binding->index() == METAL_VERTEX_INDEX)
				continue;

			SMetalUniform u{ binding->name()->utf8String(), (u32)binding->index(),
					buffer ?
					(u32)static_cast<const MTL::BufferBinding*>(binding)->bufferDataSize() : 0,
					Program->ValueBytes, fragment, !buffer };
			Program->ValueBytes += (u.Size + 15) & ~15u;

			//! Chain it behind the last slot of the same name
			for (u32 i = 0; i < Program->Uniforms.size(); ++i)
				if (Program->Uniforms[i].Name == u.Name && Program->Uniforms[i].Next < 0)
					Program->Uniforms[i].Next = (s32)Program->Uniforms.size();

			Program->Uniforms.push_back(u);
		}
	}

	bool writeConstant(u32 index, const f32* floats, u32 count) IRR_OVERRIDE
	{
		const SMetalUniform& u = Program->Uniforms[index];
		if (u.Texture || !u.Size || u.Offset + u.Size > Values.size())
			return false;

		//! The game sets every constant before each draw: an unchanged one is not sent again, so
		//! the GPU driver keeps the stage's arguments
		const u32 bytes = core::min_(count * (u32)sizeof(f32), u.Size);
		u8* value = Values.data() + u.Offset;
		if (memcmp(value, floats, bytes))
		{
			memcpy(value, floats, bytes);
			Stale[index] = 1;
		}
		return true;
	}

	//! Packed constant values, and which ones are yet to be sent
	std::vector<u8> Values;
	std::vector<u8> Stale;
};


static void bindVertices(CMetalDriver::SImpl* impl, MTL::Buffer* buffer, u32 offset)
{
	if (buffer != impl->BoundVertices)
	{
		impl->Encoder->setVertexBuffer(buffer, offset, METAL_VERTEX_INDEX);
		impl->BoundVertices = (buffer);
		impl->BoundVertexOffset = offset;
	}
	else if (offset != impl->BoundVertexOffset)
	{
		impl->Encoder->setVertexBufferOffset(offset, METAL_VERTEX_INDEX);
		impl->BoundVertexOffset = offset;
	}
}


bool CMetalDriver::bindMaterialPipeline(E_VERTEX_TYPE vType)
{
	Impl->bindFill(Material.Wireframe ? MTL::TriangleFillModeLines : MTL::TriangleFillModeFill);

	Impl->bindCull((MTL::CullMode)cullMode());
	Impl->bindDepth(Impl->DepthStates[depthCompare()][depthWrite() ? 1 : 0].get());
	//! glPolygonOffset(1, factor) back or (-1, -factor) forward, as COpenGLDriver sets it
	const f32 side = !Material.PolygonOffsetFactor ? 0.0f :
			(Material.PolygonOffsetDirection == EPO_BACK ? 1.0f : -1.0f);
	Impl->bindDepthBias(side * Material.PolygonOffsetFactor, side);

	//! A program without a pipeline draws with the material the game named for it
	ProgramBound = ShaderRenderer && ShaderRenderer->bind(vType);
	if (ProgramBound)
		return true;

	const E_MATERIAL_TYPE base = ShaderRenderer ?
			ShaderRenderer->baseMaterial() : Material.MaterialType;
	const u32 blend = blendState(base);
	const bool textured = Material.getTexture(0) != nullptr;
	MTL::RenderPipelineState* pipeline = pipelineFor(Impl, textured, alphaTested(base), blend,
			vType, alphaSourceFor(base, textured), Material.ColorMask);
	if (!pipeline)
		return false;

	Impl->bindPipeline(pipeline);
	//! After the pipeline that reads it; a program binds the textures it reads itself
	if (CMetalTexture* texture = static_cast<CMetalTexture*>(Material.getTexture(0)))
	{
		Impl->bindTexture(texture->drawn());
		Impl->bindSampler(samplerFor(Impl, Material.TextureLayer[0], Material.UseMipMaps));
	}
	//! An array a node program left in the slot does not fit these stages
	else if (Impl->BoundTexture && Impl->BoundTexture->textureType() == MTL::TextureType2DArray)
		Impl->bindTexture(nullptr);
	return true;
}


static void setScissor(CMetalDriver::SImpl* impl, const MTL::ScissorRect& rect)
{
	if (memcmp(&rect, &impl->BoundScissor, sizeof(rect)) == 0)
		return;

	impl->Encoder->setScissorRect(rect);
	impl->BoundScissor = rect;
}


//! Every draw but the clipped 2D quads covers the whole target
static void setFullScissor(CMetalDriver::SImpl* impl, const core::dimension2d<u32>& target)
{
	setScissor(impl, MTL::ScissorRect{ 0, 0, target.Width, target.Height });
}


void CMetalDriver::bindDrawState()
{
	setFullScissor(Impl, getCurrentRenderTargetSize());

	//! Game programs set their own constants
	if (ProgramBound)
		return;

	const SDriverUniforms uniforms = fixedUniforms();
	const SDriverFog fog = fixedFog(ShaderRenderer ?
			ShaderRenderer->baseMaterial() : Material.MaterialType);

	//! Matrices go with each bind, the fog only when it changes
	Impl->TwoDStanding = false;
	Impl->Encoder->setVertexBytes(&uniforms, sizeof(uniforms), METAL_UNIFORM_INDEX);

	if (!Impl->Fog || memcmp(&*Impl->Fog, &fog, sizeof(fog)) != 0)
	{
		Impl->Encoder->setFragmentBytes(&fog, sizeof(fog), METAL_FOG_INDEX);
		Impl->Fog = fog;
	}
}


static_assert(MTL::IndexTypeUInt16 == (NS::UInteger)EIT_16BIT &&
		MTL::IndexTypeUInt32 == (NS::UInteger)EIT_32BIT);


CNullDriver::SHWBufferLink* CMetalDriver::createHardwareBuffer(const scene::IMeshBuffer* mb)
{
	//! Not without a frame: the pools take back what meshes gave up only as a frame starts
	return Impl->Started ? createMeshLink(Impl->Meshes, mb) : nullptr;
}


void CMetalDriver::drawLink(CNullDriver::SHWBufferLink* each, u32& bound)
{
	SImpl::SMeshes::SLink* link = static_cast<SImpl::SMeshes::SLink*>(each);
	if (!link || !meshToDraw(Impl->Meshes, link, openPass()))
		return;
	const u32 layout = (u32)link->VertexType;
	if (layout != bound)
	{
		bound = bindMaterialPipeline(link->VertexType) ? layout : ~0u;
		if (bound != layout)
			return;
		bindDrawState();
	}
	MTL::Buffer* indices = link->Quads ? Impl->QuadOrder.get() : link->Indices.get();
	//! Pooled chunks sit at their pool's range in an arena
	u32 indexOffset = link->FirstIndex * (link->IndexType == EIT_32BIT ? 4 : 2);
	//! Indices that change between draws go through the frame's ring
	std::pair<NS::SharedPtr<MTL::Buffer>, u32> streamed;
	if (link->Streamed)
	{
		streamed = stageInto(Impl, link->MeshBuffer->getIndices(),
				link->IndexCount * (link->IndexType == EIT_32BIT ? 4 : 2));
		if (!streamed.first)
			return;
		indices = streamed.first.get();
		indexOffset = streamed.second;
	}
	link->DrawnAt = Impl->FrameCounter;
	//! A chunk at a whole vertex of its arena starts there with the arena bound at 0, so the
	//! buffer stays bound across draws; the rarer vertex sizes bind at their chunk
	const bool shift = Impl->BaseVertex && !link->Binding;
	bindVertices(Impl, link->Vertices.get(), shift ? 0 :
			link->Binding + link->BaseVertex * getVertexPitchFromType(link->VertexType));
	if (shift)
		Impl->Encoder->drawIndexedPrimitives(MTL::PrimitiveTypeTriangle,
				(NS::UInteger)link->IndexCount, (MTL::IndexType)link->IndexType, indices,
				(NS::UInteger)indexOffset, 1, (NS::Integer)link->BaseVertex, 0);
	else
		Impl->Encoder->drawIndexedPrimitives(MTL::PrimitiveTypeTriangle,
				(NS::UInteger)link->IndexCount, (MTL::IndexType)link->IndexType, indices,
				(NS::UInteger)indexOffset);
}


void CMetalDriver::deleteHardwareBuffer(CNullDriver::SHWBufferLink* link)
{
	if (link)
		Impl->Meshes.release(static_cast<SImpl::SMeshes::SLink*>(link));
	CNullDriver::deleteHardwareBuffer(link);
}


void CMetalDriver::drawTriangleList(const void* vertices, u32 vertexCount, const void* indexList,
		u32 indexCount, E_VERTEX_TYPE vType, E_INDEX_TYPE iType)
{
	if (!openPass())
		return;

	const auto [vertexBuffer, vertexAt] = stageInto(Impl, vertices,
			vertexCount * getVertexPitchFromType(vType));
	const auto [indexBuffer, indexAt] = stageInto(Impl, indexList,
			indexCount * (iType == EIT_32BIT ? 4 : 2));
	if (!vertexBuffer || !indexBuffer)
		return;

	if (!bindMaterialPipeline(vType))
		return;
	bindDrawState();
	bindVertices(Impl, vertexBuffer.get(), vertexAt);
	Impl->Encoder->drawIndexedPrimitives(MTL::PrimitiveTypeTriangle, (NS::UInteger)indexCount,
			(MTL::IndexType)iType, indexBuffer.get(), (NS::UInteger)indexAt);
}


void CMetalDriver::bind2DState()
{
	//! Always rebound: 3D draws change them without clearing TwoDStanding
	Impl->bindDepth(Impl->DepthStates[ECFN_DISABLED][0].get());
	Impl->bindCull(MTL::CullModeNone);
	Impl->bindFill(MTL::TriangleFillModeFill);

	if (Impl->TwoDStanding)
		return;

	SDriverUniforms uniforms = {};
	uniforms.worldViewProj = ortho2D();
	const SDriverFog fog = {};

	Impl->Encoder->setVertexBytes(&uniforms, sizeof(uniforms), METAL_UNIFORM_INDEX);
	Impl->Encoder->setFragmentBytes(&fog, sizeof(fog), METAL_FOG_INDEX);
	Impl->Fog.reset();
	Impl->TwoDStanding = true;
}


void CMetalDriver::drawQuads2D(const ITexture* texture, const S3DVertex* quads, u32 count,
		const core::rect<s32>* clip, bool alpha, bool alphaChannel)
{
	if (!count || !openPass())
		return;

	const core::dimension2d<u32>& target = getCurrentRenderTargetSize();
	core::rect<s32> scissor(0, 0, (s32)target.Width, (s32)target.Height);
	if (clip)
	{
		//! Metal rejects a scissor that leaves the attachment
		scissor.clipAgainst(*clip);
		if (scissor.getWidth() <= 0 || scissor.getHeight() <= 0)
			return;
	}

	const auto [vertexBuffer, vertexAt] = stageInto(Impl, quads,
			count * 4 * sizeof(S3DVertex), true);
	if (!vertexBuffer || !Impl->QuadOrder)
		return;

	const CMetalTexture* metal = static_cast<const CMetalTexture*>(texture);
	//! Texture alpha only with a texture and alphaChannel
	alphaChannel &= metal != nullptr;
	MTL::RenderPipelineState* pipeline = pipelineFor(Impl, metal != nullptr, false,
			alpha || alphaChannel ? DRIVER_BLEND_ALPHA : 0, EVT_STANDARD,
			alphaSource2D(metal != nullptr, alpha, alphaChannel));
	if (!pipeline)
		return;

	Impl->bindPipeline(pipeline);
	if (metal)
	{
		//! Filter and wrap from the 2D material's first layer
		Impl->bindTexture(metal->drawn());
		Impl->bindSampler(samplerFor(Impl, material2D().TextureLayer[0], material2D().UseMipMaps));
	}
	//! As for the fixed 3D stages
	else if (Impl->BoundTexture && Impl->BoundTexture->textureType() == MTL::TextureType2DArray)
		Impl->bindTexture(nullptr);

	setScissor(Impl, MTL::ScissorRect{ (NS::UInteger)scissor.UpperLeftCorner.X,
			(NS::UInteger)scissor.UpperLeftCorner.Y, (NS::UInteger)scissor.getWidth(),
			(NS::UInteger)scissor.getHeight() });

	bind2DState();
	//! More quads than the shared indices cover go in parts
	for (u32 done = 0; done < count; done += DRIVER_QUAD_ORDER_QUADS)
	{
		bindVertices(Impl, vertexBuffer.get(), vertexAt + done * 4 * (u32)sizeof(S3DVertex));
		Impl->Encoder->drawIndexedPrimitives(MTL::PrimitiveTypeTriangle,
				(NS::UInteger)core::min_(count - done, DRIVER_QUAD_ORDER_QUADS) * 6,
				MTL::IndexTypeUInt16, Impl->QuadOrder.get(), (NS::UInteger)0);
	}
}


void CMetalDriver::draw3DLine(const core::vector3df& start, const core::vector3df& end,
		SColor color)
{
	if (!MaterialVisible || !openPass())
		return;

	//! Metal lines are 1 pixel wide; a thicker one is a quad
	S3DVertex line[4];
	const u32 count = lineVertices(ActiveViewPort, start, end, color, line);
	const auto [vertexBuffer, vertexAt] = stageInto(Impl, line, count * sizeof(S3DVertex));
	if (!vertexBuffer)
		return;

	MTL::RenderPipelineState* pipeline = pipelineFor(Impl, false, false,
			color.getAlpha() < 255 ? DRIVER_BLEND_ALPHA : 0, EVT_STANDARD, 0, Material.ColorMask);
	if (!pipeline)
		return;

	//! Draws with the driver's pipeline, not the game's program
	ProgramBound = false;

	Impl->bindPipeline(pipeline);
	//! No culling: the quad's winding follows the line's direction
	Impl->bindCull(MTL::CullModeNone);
	Impl->bindFill(MTL::TriangleFillModeFill);
	//! OpenGL offsets only filled polygons, not lines
	Impl->bindDepthBias(0.0f, 0.0f);
	//! The material's depth test, not the 2D one
	Impl->bindDepth(Impl->DepthStates[depthCompare()][depthWrite() ? 1 : 0].get());
	bindDrawState();
	bindVertices(Impl, vertexBuffer.get(), vertexAt);
	Impl->Encoder->drawPrimitives((count == 4 ? MTL::PrimitiveTypeTriangleStrip :
			MTL::PrimitiveTypeLine), (NS::UInteger)0, (NS::UInteger)count);
}


//! vertexProgram and fragmentProgram hold the stages' MSL, which builds now; the program takes
//! its functions at first use
bool CMetalDriver::addPrecompiledShader(const c8* name, const void* vertexProgram, u32 vertexSize,
		const void* fragmentProgram, u32 fragmentSize)
{
	if (!name || !vertexProgram || !fragmentProgram || !vertexSize || !fragmentSize)
		return false;

	//! A name registered again keeps its first program
	for (u32 i = 0; i < Programs.size(); ++i)
		if (Programs[i]->Name == name)
			return true;

	const c8* vertex = (const c8*)vertexProgram;
	const c8* fragment = (const c8*)fragmentProgram;
	SMetalShaderProgram* program = new SMetalShaderProgram();
	program->Name = name;
	program->VertexStage = buildStage(Impl, std::string(vertex, strnlen(vertex, vertexSize)));
	program->FragmentStage = buildStage(Impl,
			std::string(fragment, strnlen(fragment, fragmentSize)));
	Programs.push_back(program);
	return true;
}


//! The functions skip the constants they do not declare, so one set serves every program
void CMetalDriver::setGameConstant(u32 id, u32 bits, u32 type)
{
	if (id < 16)
		return;
	core::array<SImpl::SGameConstant>& constants = Impl->GameConstants;
	const u32 index = id - 16;
	if (index < constants.size() && constants[index].Bits == bits &&
			constants[index].Type == type)
		return;
	while (constants.size() <= index)
		constants.push_back({ 0, 0 });
	constants[index] = { bits, type };
	Impl->GameConstantValues = NS::TransferPtr(MTL::FunctionConstantValues::alloc()->init());
	for (u32 i = 0; i < constants.size(); ++i)
	{
		//! A bool takes 1 byte, a float or an int its 4
		const bool set = constants[i].Bits != 0;
		const MTL::DataType type = constants[i].Type == 0 ? MTL::DataTypeBool :
				(constants[i].Type == 1 ? MTL::DataTypeFloat : MTL::DataTypeInt);
		Impl->GameConstantValues->setConstantValue(type == MTL::DataTypeBool ?
				(const void*)&set : &constants[i].Bits, type, (NS::UInteger)(16 + i));
	}

	//! The programs take their functions and pipelines anew at next use
	for (u32 i = 0; i < Programs.size(); ++i)
	{
		Programs[i]->Vertex = NS::SharedPtr<MTL::Function>();
		Programs[i]->Fragment = NS::SharedPtr<MTL::Function>();
		Programs[i]->Pipelines.clear();
	}
	Impl->forgetBindings();
}


CMetalShaderRenderer* CMetalDriver::newShaderRenderer(u32 index,
		IShaderConstantSetCallBack* callback, E_MATERIAL_TYPE base, s32 userData)
{
	auto* renderer = new CMetalShaderRenderer(this, Programs[index], callback, base, userData);
	//! Builds its pipelines while the game loads, for the static meshes too
	renderer->pipelineFor(EVT_STANDARD);
	renderer->pipelineFor(EVT_STANDARD_PACKED);
	return renderer;
}


void CMetalDriver::applyViewPort(const core::rect<s32>& area)
{
	ActiveViewPort = area;

	if (!Impl->Encoder)
		return;

	//! Top left origin, as in core::rect
	const MTL::Viewport viewport = { (f64)area.UpperLeftCorner.X, (f64)area.UpperLeftCorner.Y,
			(f64)area.getWidth(), (f64)area.getHeight(), 0.0, 1.0 };
	if (memcmp(&viewport, &Impl->BoundViewport, sizeof(viewport)) == 0)
		return;

	Impl->Encoder->setViewport(viewport);
	Impl->BoundViewport = viewport;
}


core::dimension2du CMetalDriver::getMaxTextureSize() const
{
	const u32 side = maxTextureSide(Impl->Device.get());
	return core::dimension2du(side, side);
}


ITexture* CMetalDriver::addRenderTargetTexture(const core::dimension2d<u32>& size,
		const io::path& name, const ECOLOR_FORMAT format)
{
	//! Metal aborts on a texture descriptor of no size or a side past the device limit
	if (!fitsTexture(size))
		return nullptr;

	CMetalTexture* texture = new CMetalTexture(name, size, format, Impl->Device.get(),
			Impl->PackedTextures);
	if (!texture->handle())
	{
		texture->drop();
		return nullptr;
	}
	addTexture(texture);
	texture->drop();
	return texture;
}


IRenderTarget* CMetalDriver::addRenderTarget()
{
	CMetalRenderTarget* target = new CMetalRenderTarget(ScreenSize);
	RenderTargets.push_back(target);
	return target;
}


bool CMetalDriver::setRenderTargetEx(IRenderTarget* target, u16 clearFlag, SColor clearColor,
		f32 clearDepth, u8)
{
	if (target && target->getDriverType() != EDT_METAL)
	{
		os::Printer::log("Fatal Error: Tried to set a render target not owned by this driver.",
				ELL_ERROR);
		return false;
	}

	leavePass();

	CurrentRenderTarget = target;
	CurrentRenderTargetSize = target ? static_cast<CMetalRenderTarget*>(target)->getSize() :
			core::dimension2d<u32>(0, 0);
	const core::dimension2d<u32>& size = getCurrentRenderTargetSize();
	ActiveViewPort = core::rect<s32>(0, 0, (s32)size.Width, (s32)size.Height);

	if (Impl->Started)
		queuePass((clearFlag & ECBF_COLOR) != 0, clearColor, clearDepth);
	return true;
}


void CMetalDriver::clearBuffers(u16 flag, SColor, f32 depth, u8)
{
	//! Mid-pass only the depth is cleared, drawn over the whole target whatever the viewport
	if (!(flag & ECBF_DEPTH))
		return;
	//! A pass not open yet starts with its depth cleared
	if (!Impl->Encoder)
	{
		if (Impl->Pending)
			Impl->Pending->Depth = depth;
		return;
	}

	const core::dimension2d<u32>& target = getCurrentRenderTargetSize();
	const core::rect<s32> kept = ActiveViewPort;
	applyViewPort(core::rect<s32>(0, 0, (s32)target.Width, (s32)target.Height));

	Impl->bindPipeline(Impl->DepthQuad.get());
	Impl->bindDepth(Impl->DepthStates[ECFN_ALWAYS][1].get());
	Impl->bindCull(MTL::CullModeNone);
	Impl->bindFill(MTL::TriangleFillModeFill);
	Impl->bindDepthBias(0.0f, 0.0f);
	setFullScissor(Impl, target);
	Impl->Encoder->setVertexBytes(&depth, sizeof(f32), METAL_UNIFORM_INDEX);
	Impl->Encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, (NS::UInteger)0, (NS::UInteger)3);
	//! The depth value took the slot of the 2D matrices
	Impl->TwoDStanding = false;

	applyViewPort(kept);
}


bool CMetalDriver::queryFeature(E_VIDEO_DRIVER_FEATURE feature) const
{
	switch (feature)
	{
	case EVDF_RENDER_TO_TARGET:
	case EVDF_BILINEAR_FILTER:
	case EVDF_MIP_MAP:
	case EVDF_RENDER_TO_FLOAT_TEXTURE:
		return true;
	default:
		break;
	}
	return CDriverCommon::queryFeature(feature);
}


u32 CMetalDriver::getGPUTimeMicros() const
{
	return Impl->GpuMicros.load(std::memory_order_relaxed);
}


void CMetalDriver::OnResize(const core::dimension2d<u32>& size)
{
	CNullDriver::OnResize(size);
	ViewPort = core::recti(0, 0, (s32)size.Width, (s32)size.Height);
	ActiveViewPort = ViewPort;
}


#if defined(_IRR_OSX_PLATFORM_)
bool CMetalDriver::paceWithDisplay(f32 fps)
{
	//! Called between frames, outside the frame's pool
	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	if (fps <= 0.0f)
	{
		if (Impl->DisplayLink && !Impl->LinkRetiring)
		{
			pauseDisplayLink(Impl->DisplayLink.get(), true);
			Impl->LinkRetiring = METAL_LINK_RETIRE_FRAMES;
		}
		return false;
	}
	if (!Impl->DisplayLink)
		Impl->DisplayLink = NS::TransferPtr(createDisplayLink(Impl->Layer.get(), fps));
	else
	{
		if (Impl->LinkRetiring)
		{
			Impl->LinkRetiring = 0;
			pauseDisplayLink(Impl->DisplayLink.get(), false);
		}
		setDisplayLinkRate(Impl->DisplayLink.get(), fps);
	}
	return Impl->DisplayLink.get();
}


void CMetalDriver::waitForDisplay()
{
	if (Impl->DisplayLink && !Impl->LinkRetiring)
		waitForDisplayLink(Impl->DisplayLink.get());
}
#endif


bool CMetalDriver::makeTextureView(ITexture* texture, ITexture* array, u32 layer)
{
	return static_cast<CMetalTexture*>(texture)->viewLayer(static_cast<CMetalTexture*>(array),
			layer);
}


ITexture* CMetalDriver::createDeviceDependentTexture2DArray(const io::path& name,
		const core::array<IImage*>& images)
{
	//! Metal takes up to 2048 layers
	if (images.size() > 2048 || !fitsTexture(images[0]->getDimension()))
		return nullptr;
	CMetalTexture* texture = new CMetalTexture(name, images, Impl->Queue.get(),
			textureFormatFor(this, Impl->PackedTextures, images[0]->getColorFormat()),
			&Impl->FrameCounter, &Impl->TextureHeaps);
	if (!texture->handle())
	{
		texture->drop();
		return nullptr;
	}
	return texture;
}


ITexture* CMetalDriver::createDeviceDependentTexture(const io::path& name, IImage* image)
{
	return new CMetalTexture(name, image, Impl->Queue.get(),
			textureFormatFor(this, Impl->PackedTextures, image->getColorFormat()),
			getTextureCreationFlag(ETCF_ALLOW_MEMORY_COPY), fitsTexture(image->getDimension()),
			&Impl->FrameCounter, &Impl->Commits,
			getTextureCreationFlag(ETCF_CREATE_MIP_MAPS) ? &Impl->Mipmaps : nullptr, &Impl->Unmade,
			getTextureCreationFlag(ETCF_ARRAY_LAYER) ? &Impl->LayerHeaps : &Impl->TextureHeaps);
}


#if 0
IImage* CMetalDriver::createScreenShot(video::ECOLOR_FORMAT format,
		video::E_RENDER_TARGET target)
{
	if (format == ECF_UNKNOWN)
		format = getColorFormat();

	//! Presented frame only, in the 4 formats converted below
	if (!Impl->Presented || target != ERT_FRAME_BUFFER ||
			(format != ECF_A1R5G5B5 && format != ECF_R5G6B5 && format != ECF_R8G8B8 &&
			format != ECF_A8R8G8B8))
		return nullptr;

	const NS::SharedPtr<NS::AutoreleasePool> pool = newAutoreleasePool();
	Impl->Submitted->waitUntilCompleted();

	const u32 width = (u32)Impl->Presented->width();
	const u32 height = (u32)Impl->Presented->height();

	//! Blits the frame into a CPU-readable texture
	MTL::TextureDescriptor* desc = MTL::TextureDescriptor::texture2DDescriptor(
			MTL::PixelFormatBGRA8Unorm, width, height, false);
	desc->setUsage(MTL::TextureUsageShaderRead);
	desc->setStorageMode(Impl->Device->supportsFamily(MTL::GPUFamilyApple1) ?
			MTL::StorageModeShared : MTL::StorageModeManaged);
	const NS::SharedPtr<MTL::Texture> readable = NS::TransferPtr(Impl->Device->newTexture(desc));
	if (!readable)
		return nullptr;

	MTL::CommandBuffer* commands = Impl->Queue->commandBuffer();
	MTL::BlitCommandEncoder* blit = commands->blitCommandEncoder();
	blit->copyFromTexture(Impl->Presented.get(), 0, 0, MTL::Origin(0, 0, 0),
			MTL::Size(width, height, 1), readable.get(), 0, 0, MTL::Origin(0, 0, 0));
	if (readable->storageMode() == MTL::StorageModeManaged)
		blit->synchronizeResource(readable.get());
	blit->endEncoding();
	commands->commit();
	commands->waitUntilCompleted();

	IImage* image = new CImage(ECF_A8R8G8B8, core::dimension2du(width, height));
	//! BGRA8 in memory is ECF_A8R8G8B8, top-down: no swizzle, no flip
	readable->getBytes(image->getData(), width * 4, MTL::Region::Make2D(0, 0, width, height), 0);

	if (format != ECF_A8R8G8B8)
	{
		IImage* wanted = new CImage(format, image->getDimension());
		CColorConverter::convert_viaFormat(image->getData(), ECF_A8R8G8B8,
				(s32)(width * height), wanted->getData(), format);
		image->drop();
		return wanted;
	}
	return image;
}
#endif


IVideoDriver* createMetalDriver(const SIrrlichtCreationParameters& params,
		io::IFileSystem* io, CIrrDeviceSDL* device)
{
	CMetalDriver* driver = new CMetalDriver(params, io);
	if (!driver->genericDriverInit(params, device))
	{
		driver->drop();
		return nullptr;
	}
	return driver;
}

} // end namespace irr::video

#endif // _IRR_COMPILE_WITH_METAL_
