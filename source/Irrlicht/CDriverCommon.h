// Copyright (C) 2026 Maksym H.
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in irrlicht.h

#ifndef IRR_C_DRIVER_COMMON_H_INCLUDED
#define IRR_C_DRIVER_COMMON_H_INCLUDED

#include "CImage.h"
#include "CNullDriver.h"
#include "IFileSystem.h"
#include "IMaterialRenderer.h"
#include "IMaterialRendererServices.h"
#include "IReadFile.h"
#include "IRenderTarget.h"
#include "IShaderConstantSetCallBack.h"
#include "S3DVertex.h"
#include "SColor.h"
#include "irrArray.h"
#include "matrix4.h"
#include "os.h"
#include "rect.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

//! What the Metal, Vulkan and OpenGL ES drivers share
namespace irr::video
{

//! The widest line drawn, as wide as OpenGL goes
static constexpr f32 DRIVER_MAX_LINE_WIDTH = 16.0f;

inline bool readWhole(io::IFileSystem* fs, const io::path& path, std::vector<c8>& out)
{
	io::IReadFile* file = fs ? fs->createAndOpenFile(path) : nullptr;
	if (!file)
		return false;

	out.resize((size_t)file->getSize());
	const bool read = out.size() && file->read(out.data(), out.size()) == out.size();
	file->drop();
	return read;
}


//! Fixed pipeline constants, in 16 byte rows as MSL and std140 lay them out
struct SDriverUniforms { core::matrix4 worldViewProj, worldView; };
struct SDriverFog { f32 color[4]; f32 scale, end; u32 mode; f32 alphaRef; };
static_assert(sizeof(SDriverUniforms) == 128 && sizeof(SDriverFog) == 32);


//! A blend state: E_BLEND_OPERATION at bit 16 over the factors, packed as
//! pack_textureBlendFuncSeparate packs them
static constexpr u32 DRIVER_BLEND_ALPHA = EBO_ADD << 16 | EBF_SRC_ALPHA << 12 |
		EBF_ONE_MINUS_SRC_ALPHA << 8 | EBF_SRC_ALPHA << 4 | EBF_ONE_MINUS_SRC_ALPHA;

//! E_BLEND_OPERATION as MTL::BlendOperation and VkBlendOp number it; no factor or alpha variants
//! of min and max, as OpenGL without their extensions
static constexpr u32 DRIVER_BLEND_OPERATIONS[EBO_MAX_ALPHA + 1] = {
	0, // EBO_NONE: add
	0, // EBO_ADD
	1, // EBO_SUBTRACT
	2, // EBO_REVSUBTRACT
	3, // EBO_MIN
	4, // EBO_MAX
	3, // EBO_MIN_FACTOR: min
	4, // EBO_MAX_FACTOR: max
	3, // EBO_MIN_ALPHA: min
	4, // EBO_MAX_ALPHA: max
};


//! Blend of a material type: 0 none
inline u32 blendFor(E_MATERIAL_TYPE type)
{
	return type == EMT_TRANSPARENT_ALPHA_CHANNEL ||
			type == EMT_ONETEXTURE_BLEND ? DRIVER_BLEND_ALPHA : 0;
}

//! Whether a material type cuts at its alpha reference
inline bool alphaTested(E_MATERIAL_TYPE type)
{
	return type == EMT_TRANSPARENT_ALPHA_CHANNEL || type == EMT_TRANSPARENT_ALPHA_CHANNEL_REF;
}

//! Alpha of the fixed stages: 0 the vertex's times the texture's, 1 the texture's, 2 the
//! vertex's; with a texture the alpha tested types take its alpha alone
inline u32 alphaSourceFor(E_MATERIAL_TYPE type, bool textured)
{
	return textured && alphaTested(type) ? 1 : 0;
}

//! A 2D draw takes a texture's alpha only with its alpha channel
inline u32 alphaSource2D(bool textured, bool alpha, bool alphaChannel)
{
	return textured && alpha && !alphaChannel ? 2 : 0;
}

//! The sampler a material layer asks for; nearest takes the nearest texels whatever it asks
struct SDriverSampler
{
	SDriverSampler(const SMaterialLayer& layer, bool mipmaps, bool nearest) :
			Bilinear(layer.BilinearFilter && !nearest),
			Trilinear(layer.TrilinearFilter && !nearest), Mipmaps(mipmaps),
			Anisotropy(nearest ? 0 : core::min_((u32)layer.AnisotropicFilter, 16u)),
			WrapU(layer.TextureWrapU), WrapV(layer.TextureWrapV)
	{
	}

	bool smooth() const { return Bilinear || Trilinear; }
	u32 key() const
	{
		return (Bilinear ? 1 : 0) | (Trilinear ? 2 : 0) | (Mipmaps ? 4 : 0) | (WrapU << 3) |
				(WrapV << 7) | (Anisotropy << 16);
	}

	bool Bilinear, Trilinear, Mipmaps;
	u32 Anisotropy, WrapU, WrapV;
};

//! Blend state of a draw with the material as the given type, to the screen or a texture
inline u32 driverBlend(E_MATERIAL_TYPE type, const SMaterial& material, bool screen)
{
	//! Min and max ignore the factors, so they blend over a type that does not, as on OpenGL
	if (!blendFor(type))
		return material.BlendOperation >= EBO_MIN ? (u32)material.BlendOperation << 16 : 0;
	//! EBO_NONE adds, as OpenGL's equation starts
	const u32 operation = material.BlendOperation == EBO_NONE ?
			EBO_ADD : material.BlendOperation;
	f32 param = material.MaterialTypeParam;
	u32 blend = operation << 16 |
			((type == EMT_ONETEXTURE_BLEND ? IR(param) : DRIVER_BLEND_ALPHA) & 0xFFFF);
	//! The screen reads as having no alpha, as on OpenGL ES: destination alpha is 1
	for (u32 shift = 0; screen && shift < 16; shift += 4)
	{
		const u32 factor = blend >> shift & 15;
		if (factor == EBF_DST_ALPHA)
			blend ^= (u32)(EBF_DST_ALPHA ^ EBF_ONE) << shift;
		else if (factor == EBF_ONE_MINUS_DST_ALPHA)
			blend &= ~(15u << shift);
	}
	return blend;
}


//! E_COMPARISON_FUNC as MTL::CompareFunction and VkCompareOp number it; ECFN_DISABLED always
//! passes and is bound without depth writes
static constexpr u32 DRIVER_COMPARES[ECFN_NEVER + 1] = {
	7, // ECFN_DISABLED: always
	3, // ECFN_LESSEQUAL
	2, // ECFN_EQUAL
	1, // ECFN_LESS
	5, // ECFN_NOTEQUAL
	6, // ECFN_GREATEREQUAL
	4, // ECFN_GREATER
	7, // ECFN_ALWAYS
	0, // ECFN_NEVER
};

//! Depth function of the material; beyond ECFN_NEVER it tests less or equal
inline u32 driverDepthCompare(const SMaterial& material)
{
	return material.ZBuffer <= (u32)ECFN_NEVER ? material.ZBuffer : (u32)ECFN_LESSEQUAL;
}


//! Chunk sizes of the shared mesh pools: powers of 2 and 1.5 times them
static constexpr u32 DRIVER_SHARED_SIZES[] = { 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536,
		2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 98304, 131072,
		196608, 262144, 393216, 524288, 786432, 1048576, 1572864, 2097152, 3145728, 4194304 };
static constexpr u32 DRIVER_SHARED_CLASSES = std::size(DRIVER_SHARED_SIZES);
//! Smallest pool; pools of small classes hold more than 64 chunks
static constexpr u32 DRIVER_POOL_FLOOR = 64 << 10;
//! Largest pool of up to 64 chunks: a class in little use leaves less of it unused
static constexpr u32 DRIVER_POOL_CAP = 256 << 10;

//! Smallest chunk size index for the bytes, or DRIVER_SHARED_CLASSES
inline u32 sharedSizeFor(u32 bytes)
{
	return u32(std::lower_bound(std::begin(DRIVER_SHARED_SIZES), std::end(DRIVER_SHARED_SIZES),
			bytes) - std::begin(DRIVER_SHARED_SIZES));
}

inline u32 roundUp(u32 value, u32 step)
{
	return (value + step - 1) / step * step;
}

//! Positions first, then the rest of each vertex, of a length known to the compiler
template <u32 Rest>
void splitVertices(u8* __restrict to, const u8* __restrict from, u32 count)
{
	u8* rest = to + count * 12;
	for (u32 i = 0; i < count; ++i, from += 12 + Rest)
	{
		memcpy(to + i * 12, from, 12);
		memcpy(rest + i * Rest, from + 12, Rest);
	}
}

inline void splitPositions(u8* to, const u8* from, u32 count, u32 stride)
{
	(stride == 36 ? splitVertices<24> : stride == 44 ? splitVertices<32> :
			stride == 60 ? splitVertices<48> :
			splitVertices<sizeof(S3DVertexPacked) - 12>)(to, from, count);
}


//! What a GPU's name, as GL_RENDERER and Vulkan's deviceName give it, tells the drivers; each
//! takes the flags it needs and checks its API's own limits apart
struct SDriverGpuTraits
{
	//! Shared mapped pools: Mali Midgard shows frames unevenly with them, and Adreno 3xx drivers
	//! break on mapped buffers
	bool MeshBatches = true;
	//! PowerVR Series8XE: alpha-tested tiles drawn from arrays overload the texture unit
	bool SlowAlphaTestArrays = false;
	//! Mali with index-driven vertex shading fetches positions apart from the rest
	bool SplitPositions = false;
	//! Adreno, its 7xx models by names as "Adreno (TM) 730", and PowerVR GE8300 and GE8322
	bool Adreno = false, Adreno7xx = false, GE8300 = false;
};

inline SDriverGpuTraits driverGpuTraits(const c8* name)
{
	SDriverGpuTraits gpu;
	u32 model = 0;
	if (!name)
		return gpu;
	gpu.MeshBatches = strncmp(name, "Mali-T", 6) != 0 && strncmp(name, "Adreno (TM) 3", 13) != 0;
	gpu.SlowAlphaTestArrays = strncmp(name, "PowerVR Rogue GE8", 17) == 0;
	gpu.SplitPositions = strncmp(name, "Mali-G", 6) == 0 || strncmp(name, "Immortalis-G", 12) == 0;
	gpu.Adreno = strncmp(name, "Adreno", 6) == 0;
	gpu.Adreno7xx = sscanf(name, "Adreno (TM) %u", &model) == 1 && model / 100 == 7;
	gpu.GE8300 = strstr(name, "GE8300") || strstr(name, "GE8322");
	return gpu;
}


//! The driver's shared indices of quads, 4 vertices in a row each: 0 1 2, 2 3 0; they stop
//! short of 65535, which restarts a primitive on Metal
static constexpr u32 DRIVER_QUAD_ORDER_QUADS = 65535 / 4;

inline void fillQuadOrder(u16* order)
{
	for (u32 base = 0; base < DRIVER_QUAD_ORDER_QUADS * 4; base += 4, order += 6)
	{
		order[0] = (u16)base; order[1] = (u16)(base + 1); order[2] = (u16)(base + 2);
		order[3] = (u16)(base + 2); order[4] = (u16)(base + 3); order[5] = (u16)base;
	}
}

//! Whether indices draw quads of 4 vertices in a row, each split along either diagonal:
//! 0 1 2, 2 3 0 or 0 1 3, 2 3 1
inline bool drawsQuadsInARow(const u16* indices, u32 indexCount, u32 vertexCount)
{
	if (!vertexCount || vertexCount % 4 || vertexCount > DRIVER_QUAD_ORDER_QUADS * 4 ||
			indexCount != vertexCount / 4 * 6)
		return false;
	for (u32 base = 0; base < vertexCount; base += 4, indices += 6)
	{
		const u32 other = indices[2] == base + 3 ? 1 : 0;
		if (indices[0] != base || indices[1] != base + 1 || indices[2] != base + 2 + other ||
				indices[3] != base + 2 || indices[4] != base + 3 || indices[5] != base + other)
			return false;
	}
	return true;
}

//! Quads as copyQuads lays them, positions apart
template <u32 Rest>
void splitQuads(u8* __restrict to, const u8* __restrict from, u32 count, const u16* indices)
{
	u8* rest = to + count * 12;
	for (u32 base = 0; base < count; base += 4, indices += 6, from += 4 * (12 + Rest))
	{
		const u32 first = indices[2] == base + 3 ? 1 : 0;
		for (u32 i = 0; i < 4; ++i)
		{
			const u8* vertex = from + (i + first) % 4 * (12 + Rest);
			memcpy(to + (base + i) * 12, vertex, 12);
			memcpy(rest + (base + i) * Rest, vertex + 12, Rest);
		}
	}
}

//! Writes quads' vertices for the shared order: a quad split along its other diagonal starts
//! from its second vertex, which gives the same 2 triangles; apart writes the positions first
inline void copyQuads(u8* to, const u8* from, u32 count, u32 stride, const u16* indices,
		bool apart)
{
	if (apart)
		return (stride == 36 ? splitQuads<24> : stride == 44 ? splitQuads<32> :
				stride == 60 ? splitQuads<48> :
				splitQuads<sizeof(S3DVertexPacked) - 12>)(to, from, count, indices);
	//! Where the quads not copied yet start: those that stay as they are go in one piece
	u32 kept = 0;
	for (u32 base = 0; base < count; base += 4, indices += 6)
	{
		if (indices[2] == base + 3)
		{
			const u8* quad = from + base * stride;
			memcpy(to + kept * stride, from + kept * stride, (base - kept) * stride);
			memcpy(to + base * stride, quad + stride, 3 * stride);
			memcpy(to + (base + 3) * stride, quad, stride);
			kept = base + 4;
		}
	}
	memcpy(to + kept * stride, from + kept * stride, (count - kept) * stride);
}


//! A free range of an arena or a memory block
struct SDriverRange
{
	u32 Base;
	u32 Bytes;
};

//! Files a range back among the sorted free ones, joined to its neighbours
inline void freeRange(std::vector<SDriverRange>& free, u32 base, u32 bytes)
{
	const auto at = free.insert(std::find_if(free.begin(), free.end(),
			[base](const SDriverRange& range) { return range.Base >= base; }), { base, bytes });
	if (at + 1 != free.end() && at->Base + at->Bytes == (at + 1)->Base)
	{
		at->Bytes += (at + 1)->Bytes;
		free.erase(at + 1);
	}
	if (at != free.begin() && (at - 1)->Base + (at - 1)->Bytes == at->Base)
	{
		(at - 1)->Bytes += at->Bytes;
		free.erase(at);
	}
}


//! Large buffers holding shared pools: the draws of all their meshes keep one bound and move by
//! offset; TStore derives from it, makes each buffer and retires it
template <class TStore, class THandle>
class CDriverArenas
{
public:
	using SHandle = THandle;

	struct SArena
	{
		SHandle Buffer = {};
		u8* Mapped = nullptr;
		u32 Bytes = 0;
		u32 Used = 0;
		//! Free ranges sorted by start
		std::vector<SDriverRange> Free;
		//! Takes no new ranges while its pools move out, then goes
		bool Draining = false;
	};
	struct SRange
	{
		SArena* Arena = nullptr;
		u32 Base = 0;
	};
	//! Arena alignment, a multiple of the index width, the standard and the packed vertex sizes;
	//! the 2 rarer vertex sizes bind at their offset
	static constexpr u32 Align = 2016;
	static constexpr u32 ArenaBytes = (8 << 20) / Align * Align;
	//! Chunk units per kind: indices, then the 3 vertex sizes and the packed standard vertex
	static constexpr u32 Units[] = { 4, 36, 44, 60, sizeof(S3DVertexPacked) };
	static constexpr u32 Kinds = std::size(Units);
	//! Most bytes one draining pass moves
	static constexpr u32 DrainBytes = 512 << 10;

	//! Kind by vertex size, as in Units
	static u32 kindOf(u32 stride)
	{
		return stride == 44 ? 2 : stride == 60 ? 3 : stride == sizeof(S3DVertexPacked) ? 4 : 1;
	}
	static u32 chunkBytes(u32 size, u32 kind)
	{
		return roundUp(DRIVER_SHARED_SIZES[size], Units[kind]);
	}
	//! Memory the GPU reads as it is written needs no word of a write
	static void written(const SRange&, u32, u32) {}
	static u8* mapped(const SRange& range) { return range.Arena->Mapped + range.Base; }
	static SHandle handle(const SRange& range) { return range.Arena->Buffer; }
	static u32 fullness(const SRange& range) { return range.Arena->Used; }

	//! The tightest free range of the fullest arena, else a new arena
	bool make(SRange& range, u32 bytes)
	{
		SArena* best = nullptr;
		size_t at = 0;
		for (SArena* arena : Arenas)
		{
			if (arena->Draining || (best && arena->Used < best->Used))
				continue;
			for (size_t i = 0; i < arena->Free.size(); ++i)
				if (arena->Free[i].Bytes >= bytes &&
						(best != arena || arena->Free[i].Bytes < best->Free[at].Bytes))
				{
					best = arena;
					at = i;
				}
		}
		if (!best)
		{
			best = new SArena();
			best->Bytes = core::max_(ArenaBytes, bytes);
			if (!static_cast<TStore*>(this)->makeArena(best->Buffer, best->Mapped, best->Bytes))
			{
				delete best;
				return false;
			}
			best->Free.push_back({ 0, best->Bytes });
			Arenas.push_back(best);
		}

		SDriverRange& free = best->Free[at];
		range.Arena = best;
		range.Base = free.Base;
		free.Base += bytes;
		free.Bytes -= bytes;
		if (!free.Bytes)
			best->Free.erase(best->Free.begin() + (ptrdiff_t)at);
		best->Used += bytes;
		return true;
	}

	//! An arena left empty takes ranges again until the next drop
	void free(const SRange& range, u32 bytes)
	{
		if (!range.Arena)
			return;
		freeRange(range.Arena->Free, range.Base, bytes);
		range.Arena->Used -= bytes;
	}

	//! At a frame's start: retires the arenas that hold no ranges but the last one; all of them at
	//! the end
	void drop(bool all = false)
	{
		for (size_t i = 0; i < Arenas.size();)
		{
			SArena* arena = Arenas[i];
			if ((arena->Used || Arenas.size() == 1) && !all)
			{
				++i;
				continue;
			}
			static_cast<TStore*>(this)->retire(arena->Buffer);
			Arenas.erase(Arenas.begin() + (ptrdiff_t)i);
			delete arena;
		}
	}

	std::vector<SArena*> Arenas;
};


//! Mesh buffers on the GPU: static meshes in equal chunks of shared pools, the rest in their own
//! buffers; TStore holds the memory, TLinkBase is CNullDriver::SHWBufferLink
template <class TStore, class TLinkBase>
class CDriverMeshBuffers
{
public:
	using SHandle = typename TStore::SHandle;

	//! A pool cut into equal chunks
	struct SPool
	{
		//! Chunks it can still hand out
		u32 room() const { return u32(Free.size()) + (Bytes - Carved) / Chunk; }

		typename TStore::SRange Range;
		//! Index in DRIVER_SHARED_SIZES, kind, chunk length and pool length
		u32 Size = 0;
		u32 Kind = 0;
		u32 Chunk = 0;
		u32 Bytes = 0;
		//! Bytes carved from the start, chunks in use, and chunks freed
		u32 Carved = 0;
		u32 Used = 0;
		std::vector<u32> Free;
		//! Index in Pools, index in its Open list or -1, and that list:
		//! 0 over a quarter used, 1 the rest
		u32 Place = 0;
		s32 Open = -1;
		u32 Bucket = 0;
		//! Takes no new chunks while its chunks move out, then goes
		bool Draining = false;
		//! Holds one chunk the size of its data and goes once it is free
		bool Exact = false;
	};

	//! A mesh buffer: buffers of its own, or chunks of pools
	struct SLink : public TLinkBase
	{
		SLink(const scene::IMeshBuffer* mb) : TLinkBase(mb) {}

		SHandle Vertices = {};
		SHandle Indices = {};
		SPool* VertexPool = nullptr;
		SPool* IndexPool = nullptr;
		u32 VertexOffset = 0;
		u32 IndexOffset = 0;
		u32 VertexCount = 0;
		u32 IndexCount = 0;
		u64 DrawnAt = 0;
		E_VERTEX_TYPE VertexType = EVT_STANDARD;
		E_INDEX_TYPE IndexType = EIT_16BIT;
		bool Shared = false;
		//! Quads the driver draws with its shared indices: the link holds none
		bool Quads = false;
		//! Indices that change between draws: the link holds none, each draw sends the buffer's
		bool Streamed = false;
		//! What a draw needs, kept as chunks are placed so it reads no pool: where the vertices
		//! bind, the rest of each one with positions apart, the first vertex and the first index
		u32 Binding = 0;
		u32 RestBinding = 0;
		u32 BaseVertex = 0;
		u32 FirstIndex = 0;
	};

	~CDriverMeshBuffers()
	{
		for (SPool* pool : Pools)
			delete pool;
	}

	//! Copies a mesh buffer's data when it changed; false when there is none to draw
	bool update(SLink* link)
	{
		const scene::IMeshBuffer* mb = link->MeshBuffer;
		if (!mb)
			return false;
		const bool sameVertices = link->Vertices &&
				link->ChangedID_Vertex == mb->getChangedID_Vertex();
		//! Up to date while the change counters match; a buffer without its data keeps what the GPU has
		if (link->Vertices && !link->Streamed && (link->Pinned || (sameVertices &&
				link->ChangedID_Index == mb->getChangedID_Index())))
			return true;

		const u32 vertexCount = mb->getVertexCount();
		const u32 indexCount = mb->getIndexCount();
		//! A buffer that gave its data up has nothing to copy again
		if (!vertexCount || !indexCount || !mb->getVertices() || !mb->getIndices())
			return false;

		const bool again = link->IndexCount != 0;
		const u32 stride = getVertexPitchFromType(mb->getVertexType());
		const u32 vertexBytes = vertexCount * stride;
		const u32 indexBytes = indexCount * (mb->getIndexType() == EIT_32BIT ? 4 : 2);
		//! Indices that changed alone are taken to change with every draw: the vertices stay
		if (sameVertices && link->VertexCount == vertexCount)
		{
			//! Quads go back to the order their indices know
			if (link->Quads && !put(link->VertexPool, link->Vertices, link->VertexOffset,
					sharedSizeFor(vertexBytes), Store.kindOf(stride), mb->getVertices(),
					vertexBytes, stride, SplitPositions))
				return false;
			if (link->Quads)
				CopiedAgain += vertexBytes;
			give(link->IndexPool, link->Indices, link->IndexOffset);
			Store.retire(link->Indices);
			link->Quads = false;
			link->Streamed = true;
			link->IndexCount = indexCount;
			link->IndexType = mb->getIndexType();
			link->ChangedID_Index = mb->getChangedID_Index();
			placed(link);
			return true;
		}
		//! A mesh grown past the largest chunk moves to buffers of its own
		if (link->Shared && (sharedSizeFor(vertexBytes) >= DRIVER_SHARED_CLASSES ||
				sharedSizeFor(indexBytes) >= DRIVER_SHARED_CLASSES))
		{
			give(link->VertexPool, link->Vertices, link->VertexOffset);
			give(link->IndexPool, link->Indices, link->IndexOffset);
			link->Shared = false;
			link->Quads = false;
		}

		//! Quads in a row need no indices of their own
		const u16* quads = link->Shared && QuadOrder && mb->getIndexType() == EIT_16BIT &&
				drawsQuadsInARow(mb->getIndices(), indexCount, vertexCount) ?
				mb->getIndices() : nullptr;
		const bool filled = link->Shared ?
				put(link->VertexPool, link->Vertices, link->VertexOffset,
						sharedSizeFor(vertexBytes),
						Store.kindOf(stride), mb->getVertices(), vertexBytes,
						stride, SplitPositions, quads) &&
				(quads || put(link->IndexPool, link->Indices, link->IndexOffset,
						sharedSizeFor(indexBytes), 0, mb->getIndices(), indexBytes)) :
				Store.fillOwn(link->Vertices, link->DrawnAt, mb->getVertices(), vertexBytes) &&
				Store.fillOwn(link->Indices, link->DrawnAt, mb->getIndices(), indexBytes);
		if (!filled)
		{
			//! A refused refill may have left the buffer without its old data
			if (again && !(link->Vertices && (link->Indices || link->Quads || link->Streamed)))
			{
				link->IndexCount = 0;
				--Links;
			}
			return false;
		}
		if (again)
			CopiedAgain += vertexBytes + (quads ? 0 : indexBytes);
		else
			++Links;
		if (quads)
			give(link->IndexPool, link->Indices, link->IndexOffset);
		link->Quads = quads != nullptr;
		link->Streamed = false;

		link->VertexCount = vertexCount;
		link->IndexCount = indexCount;
		link->VertexType = mb->getVertexType();
		link->IndexType = mb->getIndexType();
		link->ChangedID_Vertex = mb->getChangedID_Vertex();
		link->ChangedID_Index = mb->getChangedID_Index();
		placed(link);
		//! The pools now hold a releasable buffer's only copy
		if (link->Shared)
			link->Pinned = const_cast<scene::IMeshBuffer*>(mb)->releaseData();
		return true;
	}

	//! Gives a mesh buffer's chunks back and retires its own buffers
	void release(SLink* link)
	{
		if (link->IndexCount)
			--Links;
		give(link->VertexPool, link->Vertices, link->VertexOffset);
		give(link->IndexPool, link->Indices, link->IndexOffset);
		Store.retire(link->Vertices);
		Store.retire(link->Indices);
	}

	//! At a frame's start: retires empty arenas, reuses what the ring's last frame gave back;
	//! every 100 frames drains sparse pools
	void advance(u32 ring, u64 frame, const std::list<TLinkBase*>& links)
	{
		Store.drop();
		Ring = ring;
		for (auto [pool, offset] : Freed[Ring])
		{
			pool->Free.push_back(offset);
			--pool->Used;
			place(pool);
			const std::vector<SPool*>* open = Open[pool->Size][pool->Kind];
			if (!pool->Used && (pool->Exact || pool->Draining ||
					open[0].size() + open[1].size() > 1))
				drop(pool);
		}
		Freed[Ring].clear();

		if (frame % 100)
			return;
		const bool pools = drain();
		if (!drainArena(Store.Arenas) && !pools)
			return;
		for (TLinkBase* each : links)
		{
			SLink* link = static_cast<SLink*>(each);
			move(link->VertexPool, link->Vertices, link->VertexOffset);
			move(link->IndexPool, link->Indices, link->IndexOffset);
			placed(link);
		}
	}

	//! Files a pool in Open by use; unlists it if full or draining
	void place(SPool* pool)
	{
		const bool open = !pool->Draining && pool->room();
		const u32 bucket = pool->Used * 4 * pool->Chunk > pool->Bytes ? 0 : 1;
		if (pool->Open >= 0 && (!open || bucket != pool->Bucket))
			unlist(pool);
		if (open && pool->Open < 0)
		{
			std::vector<SPool*>& pools = Open[pool->Size][pool->Kind][bucket];
			pool->Bucket = bucket;
			pool->Open = (s32)pools.size();
			pools.push_back(pool);
		}
	}

	//! Frees a pool with no chunks in use
	void drop(SPool* pool)
	{
		if (pool->Open >= 0)
			unlist(pool);
		Pools[pool->Place] = Pools.back();
		Pools[pool->Place]->Place = pool->Place;
		Pools.pop_back();
		Store.free(pool->Range, pool->Bytes);
		delete pool;
	}

	//! Drains the sparsest of the store's arenas if the others can take its pools: they move out
	//! and give their chunks back, then the store frees it; it takes no new pools meanwhile
	template <class TArena>
	bool drainArena(const std::vector<TArena*>& arenas)
	{
		if (arenas.size() < 2)
			return false;

		TArena* sparse = nullptr;
		u64 room = 0;
		for (TArena* arena : arenas)
		{
			if (arena->Draining)
				return false;
			room += arena->Bytes - arena->Used;
			if (!sparse || arena->Used < sparse->Used)
				sparse = arena;
		}
		//! Copies out of mapped memory are slow reads
		if (sparse->Used > TStore::DrainBytes ||
				room - (sparse->Bytes - sparse->Used) < sparse->Used)
			return false;

		sparse->Draining = true;
		std::vector<SPool*> pools;
		for (SPool* pool : Pools)
			if (pool->Range.Arena == sparse)
				pools.push_back(pool);
		bool moving = false;
		for (SPool* pool : pools)
		{
			if (!pool->Used)
			{
				drop(pool);
				continue;
			}
			pool->Draining = true;
			place(pool);
			moving = true;
		}
		return moving;
	}

	u64 pooledBytes() const
	{
		u64 bytes = 0;
		for (const SPool* pool : Pools)
			bytes += pool->Bytes;
		return bytes;
	}

	TStore Store;
	std::vector<SPool*> Pools;
	//! Mesh buffers that hold data, the bytes copied for those that held some already, and the
	//! bytes moved out of draining pools
	u32 Links = 0;
	u64 CopiedAgain = 0, Moved = 0;
	//! Shared chunks hold the positions first, then the rest of each vertex
	bool SplitPositions = false;
	//! The driver has shared indices for quads in a row
	bool QuadOrder = false;

private:
	//! A link's numbers for draws: its vertices bind at the arena's start when the chunk starts
	//! there on a whole vertex, else at the pool's start; with positions apart, at the chunk's
	void placed(SLink* link) const
	{
		const SPool* pool = link->VertexPool;
		const u32 stride = getVertexPitchFromType(link->VertexType);
		const u32 at = pool ? pool->Range.Base + link->VertexOffset : 0;
		link->Binding = !pool ? 0 : SplitPositions ? at : at % stride ? pool->Range.Base : 0;
		link->RestBinding = pool && SplitPositions ? at + link->VertexCount * 12 : 0;
		link->BaseVertex = (at - link->Binding) / stride;
		link->FirstIndex = link->IndexPool ? (link->IndexPool->Range.Base + link->IndexOffset) /
				(link->IndexType == EIT_32BIT ? 4 : 2) : 0;
	}

	void unlist(SPool* pool)
	{
		std::vector<SPool*>& pools = Open[pool->Size][pool->Kind][pool->Bucket];
		pools[(size_t)pool->Open] = pools.back();
		pools[(size_t)pool->Open]->Open = pool->Open;
		pools.pop_back();
		pool->Open = -1;
	}

	//! Takes a chunk from the pool in the fullest memory, over a quarter used pools
	//! first, else from a new pool; a chunk above 64 KB fits its data, its pool holds only it
	SPool* take(u32 size, u32 kind, u32 bytes, u32& offset)
	{
		SPool* taken = nullptr;
		for (u32 bucket = 0; bucket < 2 && !taken; ++bucket)
			for (SPool* pool : Open[size][kind][bucket])
				if (!taken || Store.fullness(pool->Range) > Store.fullness(taken->Range))
					taken = pool;
		if (!taken)
		{
			const u32 chunk = Store.chunkBytes(size, kind);
			taken = new SPool();
			taken->Size = size;
			taken->Kind = kind;
			taken->Exact = DRIVER_SHARED_SIZES[size] > 65536;
			taken->Chunk = taken->Exact ? roundUp(bytes, TStore::Align) : chunk;
			taken->Bytes = taken->Exact ? taken->Chunk : roundUp(core::max_(DRIVER_POOL_FLOOR,
					chunk * core::clamp(DRIVER_POOL_CAP / chunk, 1u, 64u)), TStore::Align);
			if (!Store.make(taken->Range, taken->Bytes))
			{
				delete taken;
				return nullptr;
			}
			taken->Place = (u32)Pools.size();
			Pools.push_back(taken);
		}

		if (!taken->Free.empty())
		{
			offset = taken->Free.back();
			taken->Free.pop_back();
		}
		else
		{
			offset = taken->Carved;
			taken->Carved += taken->Chunk;
		}
		++taken->Used;
		place(taken);
		return taken;
	}

	//! Gives a chunk back, reusable once no frame in flight reads it
	void give(SPool*& pool, SHandle& handle, u32& offset)
	{
		if (!pool)
			return;
		Freed[Ring].emplace_back(pool, offset);
		pool = nullptr;
		handle = SHandle();
		offset = 0;
	}

	//! Copies bytes into a new chunk of the size and kind, then gives the old chunk back
	bool put(SPool*& pool, SHandle& handle, u32& offset, u32 size, u32 kind,
			const void* data, u32 bytes, u32 stride = 0, bool apart = false,
			const u16* quads = nullptr)
	{
		u32 at = 0;
		SPool* taken = take(size, kind, bytes, at);
		if (!taken)
			return false;
		u8* to = Store.mapped(taken->Range) + at;
		if (quads)
			copyQuads(to, (const u8*)data, bytes / stride, stride, quads, apart);
		else if (apart)
			splitPositions(to, (const u8*)data, bytes / stride, stride);
		else
			memcpy(to, data, bytes);
		Store.written(taken->Range, at, bytes);
		give(pool, handle, offset);
		pool = taken;
		handle = Store.handle(taken->Range);
		offset = at;
		return true;
	}

	void move(SPool*& pool, SHandle& handle, u32& offset)
	{
		if (!pool || !pool->Draining)
			return;
		Moved += pool->Chunk;
		put(pool, handle, offset, pool->Size, pool->Kind, Store.mapped(pool->Range) + offset,
				pool->Chunk);
	}

	//! Marks the emptiest pools to drain into fuller ones, within the store's budget
	bool drain()
	{
		bool draining = false;
		u32 moving = 0;
		for (auto& kinds : Open)
			for (std::vector<SPool*>* open : kinds)
			{
				if (open[0].size() + open[1].size() < 2)
					continue;
				u32 room = 0;
				for (u32 bucket = 0; bucket < 2; ++bucket)
					for (const SPool* pool : open[bucket])
						room += pool->room();

				std::vector<SPool*> sparse(open[1]);
				//! Few pools go at a time, and std::sort takes 3 KB of code here
				while (!sparse.empty())
				{
					const auto least = std::min_element(sparse.begin(), sparse.end(),
							[](const SPool* a, const SPool* b) { return a->Used < b->Used; });
					SPool* pool = *least;
					sparse.erase(least);
					if (room < pool->room() + pool->Used ||
							moving + pool->Used * pool->Chunk > TStore::DrainBytes)
						break;
					room -= pool->room() + pool->Used;
					if (!pool->Used)
					{
						drop(pool);
						continue;
					}
					moving += pool->Used * pool->Chunk;
					pool->Draining = true;
					place(pool);
					draining = true;
				}
			}
		return draining;
	}

	//! Pools with room by size and kind, and chunks given back per ring slot
	std::vector<SPool*> Open[DRIVER_SHARED_CLASSES][TStore::Kinds][2];
	std::vector<std::pair<SPool*, u32> > Freed[TStore::Frames];
	u32 Ring = 0;
};


//! The frame's ring of draws from memory: blocks per ring slot, written again once the GPU is past
//! the slot's last frame; TStore maps and retires them
template <class TStore, class SHandle = typename TStore::SHandle>
class CDriverRing
{
public:
	//! Maps the first block of each slot ahead
	void open()
	{
		for (std::vector<SBlock>& blocks : Blocks)
		{
			SBlock block;
			if (Store->map(block.Buffer, block.Mapped, TStore::RingBytes))
				blocks.push_back(block);
		}
	}

	//! Bytes of a block a draw may take: the last TStore::Ring2DBytes are for 2D alone, so the
	//! interface still draws when the ring cannot grow
	static u32 room(bool twoD) { return TStore::RingBytes - (twoD ? 0 : TStore::Ring2DBytes); }

	//! At a frame's start: frees a block the slot did not reach last time
	void advance(u32 slot)
	{
		Slot = slot;
		Block = Used = 0;
		Refused = false;
		if (Blocks[Slot].size() > Reach[Slot] + 1)
		{
			Store->retire(Blocks[Slot].back().Buffer);
			Blocks[Slot].pop_back();
		}
		Reach[Slot] = 0;
	}

	//! Copies data at a multiple of align, with reach bytes from there in the block: its block and
	//! offset, none past room or once a block was refused in the frame
	std::pair<SHandle, u32> stage(const void* data, u32 bytes, u32 align, bool twoD = false,
			u32 reach = 0)
	{
		std::vector<SBlock>& blocks = Blocks[Slot];
		const u32 room = CDriverRing::room(twoD);
		u32 at = roundUp(Used, align);
		reach = core::max_(reach, bytes);
		if (reach > room)
			return {};
		if (Block >= blocks.size() || at + reach > room)
		{
			const u32 next = Block < blocks.size() ? Block + 1 : Block;
			if (next >= blocks.size())
			{
				SBlock block;
				if (Refused || !Store->map(block.Buffer, block.Mapped, TStore::RingBytes))
				{
					Refused = true;
					return {};
				}
				blocks.push_back(block);
			}
			Block = next;
			at = 0;
		}
		Reach[Slot] = core::max_(Reach[Slot], Block);
		memcpy(blocks[Block].Mapped + at, data, bytes);
		Used = at + bytes;
		return { blocks[Block].Buffer, at };
	}

	void clear()
	{
		for (std::vector<SBlock>& blocks : Blocks)
		{
			for (SBlock& block : blocks)
				Store->retire(block.Buffer);
			blocks.clear();
		}
	}

	TStore* Store = nullptr;

private:
	struct SBlock
	{
		SHandle Buffer = {};
		u8* Mapped = nullptr;
	};

	std::vector<SBlock> Blocks[TStore::Frames];
	//! The frame's slot, block and bytes used in it, and the furthest block each slot reached
	u32 Slot = 0, Block = 0, Used = 0;
	u32 Reach[TStore::Frames] = {};
	bool Refused = false;
};


//! A 16 bit image stays 16 bit where the device takes it, unless the game asks for 32 bits
inline ECOLOR_FORMAT textureFormatFor(const IVideoDriver* driver, bool packed, ECOLOR_FORMAT format)
{
	const bool sixteen = (format == ECF_A1R5G5B5 || format == ECF_R5G6B5) &&
			!driver->getTextureCreationFlag(ETCF_ALWAYS_32_BIT);
	return packed && sixteen ? format : ECF_A8R8G8B8;
}


//! A texture on the GPU; the image it keeps, or a copy from lock to unlock, stands for its pixels
class CDriverTexture : public ITexture
{
public:
	~CDriverTexture() IRR_OVERRIDE
	{
		if (Locked)
			Locked->drop();
		if (Image)
			Image->drop();
		if (ViewOf)
			ViewOf->drop();
	}

	void* lock(E_TEXTURE_LOCK_MODE mode = ETLM_READ_WRITE, u32 mipmapLevel = 0, u32 layer = 0,
			E_TEXTURE_LOCK_FLAGS = ETLF_FLIP_Y_UP_RTT) IRR_OVERRIDE
	{
		LockReadOnly = mode == ETLM_READ_ONLY;
		if (Image)
			return Image->getData();

		//! Only level 0 of a single layer exists; render targets stay on the GPU
		if (!made() || mipmapLevel || layer || IsRenderTarget)
			return nullptr;

		if (!Locked)
		{
			Locked = new CImage(ColorFormat, Size);
			if (mode != ETLM_WRITE_ONLY)
				read(Locked);
		}
		return Locked->getData();
	}

	void unlock() IRR_OVERRIDE
	{
		IImage* const written = LockReadOnly ? nullptr : (Image ? Image : Locked);
		LockReadOnly = false;
		if (written)
			write(written);

		if (Locked)
		{
			Locked->drop();
			Locked = nullptr;
		}
	}

	//! Every upload rebuilds the levels
	void regenerateMipMapLevels(void* = nullptr, u32 = 0) IRR_OVERRIDE {}

protected:
	CDriverTexture(const io::path& name, E_DRIVER_TYPE driver) : ITexture(name, ETT_2D)
	{
		DriverType = driver;
	}

	//! Takes the image's size; copies it in the format if the game keeps it or the formats differ
	CDriverTexture(const io::path& name, E_DRIVER_TYPE driver, IImage* image, ECOLOR_FORMAT format,
			bool keep)
		: CDriverTexture(name, driver)
	{
		setFormatAndSize(image->getColorFormat(), format, image->getDimension());
		if (keep || OriginalColorFormat != ColorFormat)
		{
			Image = new CImage(ColorFormat, Size);
			image->copyTo(Image);
		}
	}

	void setFormatAndSize(ECOLOR_FORMAT original, ECOLOR_FORMAT format,
			const core::dimension2du& size)
	{
		OriginalColorFormat = original;
		ColorFormat = format;
		OriginalSize = size;
		Size = size;
		Pitch = Size.Width * IImage::getBitsPerPixelFromFormat(ColorFormat) / 8;
	}

	//! Keeps a copy of the pixels till the texture gets memory
	void waitForMemory(IImage* image, bool keep)
	{
		if (!Image)
		{
			Image = new CImage(ColorFormat, Size);
			image->copyTo(Image);
		}
		Keep = keep;
	}

	//! The image grabbed if it is in the format, else a copy in it; the caller drops it
	static IImage* inFormat(IImage* image, ECOLOR_FORMAT format)
	{
		if (image->getColorFormat() == format)
		{
			image->grab();
			return image;
		}
		IImage* copy = new CImage(format, image->getDimension());
		image->copyTo(copy);
		return copy;
	}

	//! Holds the array whose layer the texture shows from now on
	void holdArray(ITexture* array, u32 layer)
	{
		array->grab();
		ViewOf = array;
		ViewLayer = layer;
	}

	//! Drops the copy of the first upload unless the game keeps it
	void settle(bool keep)
	{
		if (!keep && Image)
		{
			Image->drop();
			Image = nullptr;
		}
	}

	//! Whether the GPU holds the texture
	virtual bool made() const = 0;
	//! Reads the pixels back, in Size and ColorFormat
	virtual void read(IImage* into) = 0;
	virtual void write(const IImage* pixels) = 0;

	IImage* Image = nullptr;
	//! Copy from lock to unlock of a texture that keeps no image
	IImage* Locked = nullptr;
	bool LockReadOnly = false;
	//! Whether the game keeps the image, for a texture that waits for memory
	bool Keep = false;
	//! The array of a texture that is a view of its layer, which it reads and writes
	ITexture* ViewOf = nullptr;
	u32 ViewLayer = 0;
};


//! A target of one colour texture and a depth one, both of the driver
class CDriverRenderTarget : public IRenderTarget
{
public:
	void setTextures(ITexture* const* textures, u32 numTextures, ITexture* depthStencil,
			const E_CUBE_SURFACE*, u32) IRR_OVERRIDE
	{
		ITexture* color = numTextures && textures[0] &&
				textures[0]->getDriverType() == DriverType ? textures[0] : nullptr;
		ITexture* depth = depthStencil && depthStencil->getDriverType() == DriverType ?
				depthStencil : nullptr;
		if (color == texture() && depth == DepthStencil)
			return;
		//! Grab before drop: the new ones may be the old
		if (color)
			color->grab();
		if (depth)
			depth->grab();
		if (texture())
			Textures[0]->drop();
		if (DepthStencil)
			DepthStencil->drop();

		Textures.set_used(color ? 1 : 0);
		if (color)
			Textures[0] = color;
		DepthStencil = depth;
		changed();
	}

	ITexture* texture() const { return Textures.size() ? Textures[0] : nullptr; }

protected:
	CDriverRenderTarget(E_DRIVER_TYPE driver) { DriverType = driver; }

	//! Called after the textures change
	virtual void changed() {}
};


//! A built-in type's renderer, which only reports transparency
class CDriverMaterialRenderer : public IMaterialRenderer
{
public:
	CDriverMaterialRenderer(bool transparent) : Transparent(transparent) {}
	bool isTransparent() const IRR_OVERRIDE { return Transparent; }
private:
	bool Transparent;
};


//! What every driver keeps of a prebuilt program
struct SDriverProgram
{
	std::string Name;
	//! The functions of the library that make its stages
	std::string VertexStage, FragmentStage;
	//! The vertex types whose pipelines build with the program's renderer, a bit each
	u32 VertexTypes = 0;
	//! Whether the driver made it, at its first material
	bool Made = false;
};


//! Chains each constant of a program to the next one of the same name
template <class TUniform>
void linkUniforms(std::vector<TUniform>& uniforms)
{
	for (u32 i = 0; i < uniforms.size(); ++i)
		for (u32 j = i + 1; j < uniforms.size(); ++j)
			if (uniforms[j].Name == uniforms[i].Name)
			{
				uniforms[i].Next = (s32)j;
				break;
			}
}


//! A game program's renderer; the driver's own class keeps and sends the constant values
template <class TDriver, class TProgram>
class CDriverShaderRenderer : public IMaterialRenderer, public IMaterialRendererServices
{
public:
	CDriverShaderRenderer(TDriver* driver, TProgram* program, IShaderConstantSetCallBack* callback,
			E_MATERIAL_TYPE base, s32 userData)
		: Driver(driver), Program(program), CallBack(callback), UserData(userData),
			BaseMaterial(base)
	{
		if (CallBack)
			CallBack->grab();
	}

	~CDriverShaderRenderer() IRR_OVERRIDE
	{
		if (CallBack)
			CallBack->drop();
	}

	void OnSetMaterial(const SMaterial& material, const SMaterial&, bool,
			IMaterialRendererServices*) IRR_OVERRIDE
	{
		if (CallBack)
			CallBack->OnSetMaterial(material);
	}

	bool isTransparent() const IRR_OVERRIDE
	{
		return blendFor(BaseMaterial) != 0;
	}

	s32 getVertexShaderConstantID(const c8* name) IRR_OVERRIDE { return uniformID(name); }
	s32 getPixelShaderConstantID(const c8* name) IRR_OVERRIDE { return uniformID(name); }

	bool setVertexShaderConstant(s32 index, const f32* floats, int count) IRR_OVERRIDE
	{ return setConstant(index, floats, count); }

	bool setPixelShaderConstant(s32 index, const f32* floats, int count) IRR_OVERRIDE
	{ return setConstant(index, floats, count); }

	bool setVertexShaderConstant(s32 index, const s32* ints, int count) IRR_OVERRIDE
	{ return setTexture(index, ints, count); }

	bool setPixelShaderConstant(s32 index, const s32* ints, int count) IRR_OVERRIDE
	{ return setTexture(index, ints, count); }

	bool setVertexShaderConstant(s32 index, const u32* ints, int count) IRR_OVERRIDE
	{ return setTexture(index, (const s32*)ints, count); }

	bool setPixelShaderConstant(s32 index, const u32* ints, int count) IRR_OVERRIDE
	{ return setTexture(index, (const s32*)ints, count); }

	void setVertexShaderConstant(const f32*, s32, s32) IRR_OVERRIDE {}
	void setPixelShaderConstant(const f32*, s32, s32) IRR_OVERRIDE {}

	IVideoDriver* getVideoDriver() IRR_OVERRIDE { return Driver; }

	const std::string& programName() const { return Program->Name; }

	//! What the game asked to draw with when the program will not
	E_MATERIAL_TYPE baseMaterial() const { return BaseMaterial; }

	//! Builds the pipeline of a vertex type while the game loads
	virtual void prebuild(E_VERTEX_TYPE vType) {}

protected:
	bool setConstant(s32 index, const f32* floats, int count)
	{
		if (index < 0 || index >= (s32)Program->Uniforms.size() || !floats || count <= 0)
			return false;

		bool wrote = false;
		for (s32 i = index; i >= 0; i = Program->Uniforms[(u32)i].Next)
			wrote |= writeConstant((u32)i, floats, (u32)count);
		return wrote;
	}

	virtual bool writeConstant(u32 index, const f32* floats, u32 count) = 0;

	//! Sets the texture layer a sampler of the program reads
	bool setTexture(s32 index, const s32* ints, int count)
	{
		if (index < 0 || index >= (s32)Layers.size() || !ints || count <= 0 ||
				(u32)ints[0] >= MATERIAL_MAX_TEXTURES)
			return false;

		bool moved = false;
		for (s32 i = index; i >= 0; i = Program->Uniforms[(u32)i].Next)
		{
			if (!Program->Uniforms[(u32)i].Texture)
				continue;
			LayersMoved |= Layers[(u32)i] != ints[0];
			Layers[(u32)i] = ints[0];
			moved = true;
		}
		return moved;
	}

	//! The n-th texture reads layer n until the game sets another; reflection may come after the
	//! program
	void settleLayers()
	{
		if (Layers.size() == Program->Uniforms.size())
			return;
		u32 layer = 0;
		Layers.clear();
		for (u32 i = 0; i < Program->Uniforms.size(); ++i)
			Layers.push_back(Program->Uniforms[i].Texture ? (s32)layer++ : -1);
		LayersMoved = true;
	}

	s32 uniformID(const c8* name) const
	{
		for (u32 i = 0; i < Program->Uniforms.size(); ++i)
			if (Program->Uniforms[i].Name == name)
				return (s32)i;
		return -1;
	}

	TDriver* Driver;
	TProgram* Program;
	IShaderConstantSetCallBack* CallBack;
	s32 UserData;
	E_MATERIAL_TYPE BaseMaterial = EMT_SOLID;
	//! Texture layer each program constant reads, -1 for values, and whether one moved since last
	//! gathered
	std::vector<s32> Layers;
	bool LayersMoved = true;
};


//! Matrices of a 3D draw from the camera's product, which the caller keeps, and the world
inline SDriverUniforms driverFixedUniforms(const core::matrix4& viewProjection,
		const core::matrix4& view, const core::matrix4& world)
{
	SDriverUniforms uniforms = {};
	uniforms.worldViewProj.setbyproduct_nocheck(viewProjection, world);
	uniforms.worldView.setbyproduct_nocheck(view, world);
	return uniforms;
}

//! Fog and alpha test of a draw with a material as the given built-in type, from the driver's
//! fog: linear only; ALPHA_CHANNEL_REF cuts at 0.5, ALPHA_CHANNEL at MaterialTypeParam
inline SDriverFog driverFixedFog(E_MATERIAL_TYPE type, const SMaterial& material, SColor color,
		f32 start, f32 end)
{
	const SColorf c(color);
	return { { c.r, c.g, c.b, 1.0f }, 1.f / (end - start), end, material.FogEnable ? 1u : 0u,
			type == EMT_TRANSPARENT_ALPHA_CHANNEL_REF ? 0.5f :
			(type == EMT_TRANSPARENT_ALPHA_CHANNEL ? material.MaterialTypeParam : 0.f) };
}

//! A line's vertices: its 2 ends, or a fixed pixel width quad clipped at the near plane when
//! thicker than 1 pixel, over a target of width x height pixels; returns how many
inline u32 driverLineVertices(const core::matrix4& projection, const core::matrix4& modelview,
		f32 thickness, f32 width, f32 height, bool depthMinusOne, core::vector3df start,
		core::vector3df end, SColor color, S3DVertex* vertices)
{
	vertices[0] = S3DVertex(start.X, start.Y, start.Z, 0, 0, 1, color, 0, 0);
	vertices[1] = S3DVertex(end.X, end.Y, end.Z, 0, 0, 1, color, 0, 0);
	//! Perspective projections only
	if (thickness <= 1.0f || core::iszero(projection[11]))
		return 2;

	core::matrix4 inverse;
	if (!modelview.getInverse(inverse))
		return 2;

	modelview.transformVect(start);
	modelview.transformVect(end);

	//! Where the projection sends the near plane to depth 0, or -1 on OpenGL
	const f32 nearZ = core::max_(-projection[14] / (projection[10] + (depthMinusOne ? 1.f : 0.f)),
			core::ROUNDING_ERROR_f32);
	if (start.Z < nearZ && end.Z < nearZ)
		return 2;
	if (start.Z < nearZ)
		start = end + (start - end) * ((end.Z - nearZ) / (end.Z - start.Z));
	else if (end.Z < nearZ)
		end = start + (end - start) * ((start.Z - nearZ) / (start.Z - end.Z));

	//! Pixels a view unit covers at unit depth
	const f32 scaleX = projection[0] * width * 0.5f;
	const f32 scaleY = projection[5] * height * 0.5f;

	const f32 dx = end.X * scaleX / end.Z - start.X * scaleX / start.Z;
	const f32 dy = end.Y * scaleY / end.Z - start.Y * scaleY / start.Z;
	if (core::abs_(dx) < core::ROUNDING_ERROR_f32 && core::abs_(dy) < core::ROUNDING_ERROR_f32)
		return 2;

	//! An x-major line spreads vertically, a y-major one horizontally
	const f32 half = core::min_(thickness, DRIVER_MAX_LINE_WIDTH) * 0.5f;
	const bool xMajor = core::abs_(dx) >= core::abs_(dy);
	const f32 offX = xMajor ? 0.f : half / scaleX;
	const f32 offY = xMajor ? half / scaleY : 0.f;

	//! Back to view units at the depth of each end
	const core::vector3df startOffset(offX * start.Z, offY * start.Z, 0.f);
	const core::vector3df endOffset(offX * end.Z, offY * end.Z, 0.f);

	core::vector3df corners[4] = { start - startOffset, start + startOffset, end - endOffset,
			end + endOffset };
	for (u32 i = 0; i < 4; ++i)
	{
		inverse.transformVect(corners[i]);
		vertices[i] = S3DVertex(corners[i].X, corners[i].Y, corners[i].Z, 0, 0, 1, color, 0, 0);
	}
	return 4;
}

//! Pixels to clip space of a render target, origin top left, as COpenGLDriver sets it
inline core::matrix4 driverOrtho2D(const core::dimension2d<u32>& target)
{
	core::matrix4 m(core::matrix4::EM4CONST_NOTHING);
	m.buildProjectionMatrixOrthoLH((f32)target.Width, -(f32)target.Height, -1.0f, 1.0f);
	m.setTranslation(core::vector3df(-1.0f, 1.0f, 0.0f));
	return m;
}

//! Frames the report of a lost device looks back on
static constexpr u32 DRIVER_RECENT_FRAMES = 120;

//! For the report of a lost device: the frame being built, when the driver was made and came back
//! from the background, and when each of the recent frames started, in ms
struct SDriverFrames
{
	//! The first frame asked for after the background notes the return, before any wait
	void noteReturn()
	{
		if (WasAway)
			BackAt = os::Timer::getRealTime();
		WasAway = false;
	}

	//! Counts a frame that starts
	void startFrame()
	{
		noteReturn();
		StartedAt[++FrameCounter % DRIVER_RECENT_FRAMES] = os::Timer::getRealTime();
	}

	u64 FrameCounter = 0;
	u32 CreatedAt = os::Timer::getRealTime();
	u32 BackAt = 0;
	bool WasAway = false;
	u32 StartedAt[DRIVER_RECENT_FRAMES] = {};
	//! Device lost; nothing is drawn after that
	bool Lost = false;
};

//! The start of a lost device's report, on a line of its own: the frame, the seconds since the
//! driver was made and came back from the background, whether the app is away, and how long the
//! recent frames took
inline std::string driverLossReport(const SDriverFrames& frames)
{
	const u32 now = os::Timer::getRealTime();
	//! Fewer frames than that so far count from the driver's start
	const u32 oldest = frames.StartedAt[(frames.FrameCounter + 1) % DRIVER_RECENT_FRAMES];
	char back[32] = "";
	if (frames.BackAt)
		snprintf(back, sizeof(back), ", back %u s", (now - frames.BackAt) / 1000);
	char text[128];
	snprintf(text, sizeof(text), "\nframe %llu, %u s%s%s; last %u frames in %u ms",
			(unsigned long long)frames.FrameCounter, (now - frames.CreatedAt) / 1000, back,
			frames.WasAway ? ", away" : "", DRIVER_RECENT_FRAMES,
			now - (oldest ? oldest : frames.CreatedAt));
	return text;
}

//! Says once per place and result what the driver of an API could not do, so a crash report
//! carries it
inline void driverReportFailure(const c8* api, const c8* where, const c8* result = nullptr,
		const c8* detail = nullptr)
{
	std::string line = std::string(api) + " failed at " + where;
	if (result)
		line = line + ", " + result;
	os::Printer::logOnce(line.c_str(), detail, ELL_ERROR);
}

//! Marks the device lost and says so once, so a crash report carries it: what was lost, where,
//! the start of driverLossReport and what more() adds
template <class TMore>
void driverLoseDevice(SDriverFrames& frames, const c8* lost, const c8* where, TMore more)
{
	if (frames.Lost)
		return;
	frames.Lost = true;
	os::Printer::log(lost, (where + driverLossReport(frames) + more()).c_str(), ELL_ERROR);
}

//! 2D drawing as quads over a driver base
template <class TBase>
class CDriver2D : public TBase
{
public:
	using TBase::TBase;

	void draw2DImageBatch(const video::ITexture* texture,
			const core::array<core::position2d<s32> >& positions,
			const core::array<core::rect<s32> >& sourceRects,
			const core::rect<s32>* clipRect = nullptr,
			SColor color = SColor(255, 255, 255, 255),
			bool useAlphaChannelOfTexture = false) IRR_OVERRIDE
	{
		const u32 count = core::min_(positions.size(), sourceRects.size());
		if (!texture || !count)
			return;

		core::rect<s32> area;
		if (clipRect && !clipArea(*clipRect, area))
			return;

		const core::dimension2du& size = texture->getOriginalSize();
		//! It only grows, and the quads are written over what it holds
		if (BatchQuads.size() < count * 4)
			BatchQuads.resize(count * 4);
		S3DVertex* quad = BatchQuads.data();
		bool inside = true;

		for (u32 i = 0; i < count; ++i)
		{
			const core::rect<s32>& source = sourceRects[i];
			if (!source.isValid())
				continue;

			core::rect<s32> dest(positions[i], source.getSize());
			if (clipRect)
			{
				core::rect<s32> visible = dest;
				visible.clipAgainst(area);
				if (visible.getWidth() <= 0 || visible.getHeight() <= 0)
					continue;
				inside = inside && visible == dest;
			}

			const f32 u0 = (f32)source.UpperLeftCorner.X / (f32)size.Width;
			const f32 v0 = (f32)source.UpperLeftCorner.Y / (f32)size.Height;
			const f32 u1 = (f32)source.LowerRightCorner.X / (f32)size.Width;
			const f32 v1 = (f32)source.LowerRightCorner.Y / (f32)size.Height;
			const f32 x0 = (f32)dest.UpperLeftCorner.X, y0 = (f32)dest.UpperLeftCorner.Y;
			const f32 x1 = (f32)dest.LowerRightCorner.X, y1 = (f32)dest.LowerRightCorner.Y;

			quad[0] = S3DVertex(x0, y0, 0, 0, 0, 1, color, u0, v0);
			quad[1] = S3DVertex(x1, y0, 0, 0, 0, 1, color, u1, v0);
			quad[2] = S3DVertex(x1, y1, 0, 0, 0, 1, color, u1, v1);
			quad[3] = S3DVertex(x0, y1, 0, 0, 0, 1, color, u0, v1);
			quad += 4;
		}

		queueQuads2D(texture, BatchQuads.data(), (u32)(quad - BatchQuads.data()) / 4,
				inside ? nullptr : &area, color.getAlpha() < 255, useAlphaChannelOfTexture);
	}

	void draw2DImage(const video::ITexture* texture, const core::position2d<s32>& destPos,
			const core::rect<s32>& sourceRect, const core::rect<s32>* clipRect = nullptr,
			SColor color = SColor(255,255,255,255),
			bool useAlphaChannelOfTexture = false) IRR_OVERRIDE
	{
		const SColor colors[4] = { color, color, color, color };
		draw2DImage(texture, core::rect<s32>(destPos, sourceRect.getSize()), sourceRect, clipRect,
				colors, useAlphaChannelOfTexture);
	}

	//! A reversed source is drawn mirrored
	void draw2DImage(const video::ITexture* texture, const core::rect<s32>& destRect,
			const core::rect<s32>& sourceRect, const core::rect<s32>* clipRect = nullptr,
			const video::SColor* const colors = nullptr,
			bool useAlphaChannelOfTexture = false) IRR_OVERRIDE
	{
		if (!texture)
			return;

		const SColor white(255, 255, 255, 255);
		const SColor plain[4] = { white, white, white, white };
		const core::dimension2du& size = texture->getOriginalSize();
		const core::rect<f32> uv(
				(f32)sourceRect.UpperLeftCorner.X / (f32)size.Width,
				(f32)sourceRect.UpperLeftCorner.Y / (f32)size.Height,
				(f32)sourceRect.LowerRightCorner.X / (f32)size.Width,
				(f32)sourceRect.LowerRightCorner.Y / (f32)size.Height);
		const SColor* const from = colors ? colors : plain;
		//! Colours arrive upper left, lower left, lower right, upper right
		const SColor corners[4] = { from[0], from[3], from[2], from[1] };
		const bool alpha = from[0].getAlpha() < 255 || from[1].getAlpha() < 255 ||
				from[2].getAlpha() < 255 || from[3].getAlpha() < 255;
		drawQuad2D(texture, destRect, uv, corners, clipRect, alpha, useAlphaChannelOfTexture);
	}

	//! The clip only cuts: the colours stay at the corners of pos
	void draw2DRectangle(const core::rect<s32>& pos, SColor colorLeftUp, SColor colorRightUp,
			SColor colorLeftDown, SColor colorRightDown,
			const core::rect<s32>* clip = nullptr) IRR_OVERRIDE
	{
		const SColor colors[4] = { colorLeftUp, colorRightUp, colorRightDown, colorLeftDown };
		const bool blend = colorLeftUp.getAlpha() < 255 || colorRightUp.getAlpha() < 255 ||
				colorLeftDown.getAlpha() < 255 || colorRightDown.getAlpha() < 255;
		drawQuad2D(nullptr, pos, core::rect<f32>(0, 0, 1, 1), colors, clip, blend, false);
	}

	void draw2DLine(const core::position2d<s32>& start, const core::position2d<s32>& end,
			SColor color = SColor(255,255,255,255)) IRR_OVERRIDE
	{
		if (start.X == end.X || start.Y == end.Y)
		{
			//! Covers both end pixels, whichever way the line runs
			const core::rect<s32> line(core::min_(start.X, end.X), core::min_(start.Y, end.Y),
					core::max_(start.X, end.X) + 1, core::max_(start.Y, end.Y) + 1);
			draw2DRectangle(line, color, color, color, color, nullptr);
			return;
		}

		//! A strip 1 pixel across from the outer edge of the first pixel to that of the last; its
		//! corners go round the same way as those of the other 2D quads
		const f32 dx = (f32)(end.X - start.X), dy = (f32)(end.Y - start.Y);
		const bool xMajor = core::abs_(dx) >= core::abs_(dy);
		const f32 steps = core::abs_(xMajor ? dx : dy);
		const f32 ex = dx * 0.5f / steps, ey = dy * 0.5f / steps;
		const f32 nx = xMajor ? 0.f : ey, ny = xMajor ? -ex : 0.f;
		const f32 x0 = start.X + 0.5f - ex, y0 = start.Y + 0.5f - ey;
		const f32 x1 = end.X + 0.5f + ex, y1 = end.Y + 0.5f + ey;
		const S3DVertex quad[4] = {
			S3DVertex(x0 + nx, y0 + ny, 0, 0, 0, 1, color, 0, 0),
			S3DVertex(x1 + nx, y1 + ny, 0, 0, 0, 1, color, 0, 0),
			S3DVertex(x1 - nx, y1 - ny, 0, 0, 0, 1, color, 0, 0),
			S3DVertex(x0 - nx, y0 - ny, 0, 0, 0, 1, color, 0, 0) };
		queueQuads2D(nullptr, quad, 1, nullptr, color.getAlpha() < 255, false);
	}

	void drawPixel(u32 x, u32 y, const SColor& color) IRR_OVERRIDE
	{
		draw2DRectangle(core::rect<s32>((s32)x, (s32)y, (s32)x + 1, (s32)y + 1), color, color,
				color, color, nullptr);
	}

	SMaterial& getMaterial2D() IRR_OVERRIDE
	{
		flush2D();
		return TBase::getMaterial2D();
	}

	void enableMaterial2D(bool enable = true) IRR_OVERRIDE
	{
		flush2D();
		TBase::enableMaterial2D(enable);
	}

	//! Draws the 2D quads that wait for more of their texture and state
	void flush2D()
	{
		if (!JoinedQuads.empty())
			drawJoined2D();
	}

protected:
	//! Kept out of flush2D, which goes into every draw
	[[gnu::noinline]] void drawJoined2D()
	{
		//! Swapped out first, so that whatever the draw does finds nothing waiting
		FlushedQuads.swap(JoinedQuads);
		drawQuads2D(JoinedTexture, FlushedQuads.data(), (u32)FlushedQuads.size() / 4,
				JoinedClipped ? &JoinedClip : nullptr, JoinedAlpha, JoinedAlphaChannel);
		FlushedQuads.clear();
	}

	//! 2D quads wait to join the next ones of their texture and state; the driver calls flush2D
	//! before anything else it draws or changes
	void queueQuads2D(const ITexture* texture, const S3DVertex* quads, u32 count,
			const core::rect<s32>* clip, bool alpha, bool alphaChannel)
	{
		//! With the texture's alpha channel the draw blends whatever the vertex alpha
		if (texture && alphaChannel)
			alpha = false;
		if (!JoinedQuads.empty() && (texture != JoinedTexture || alpha != JoinedAlpha ||
				alphaChannel != JoinedAlphaChannel || !clip != !JoinedClipped ||
				(clip && *clip != JoinedClip)))
			flush2D();
		if (JoinedQuads.empty())
		{
			JoinedTexture = texture;
			JoinedAlpha = alpha;
			JoinedAlphaChannel = alphaChannel;
			JoinedClipped = clip != nullptr;
			if (clip)
				JoinedClip = *clip;
		}
		JoinedQuads.insert(JoinedQuads.end(), quads, quads + count * 4);
	}

	//! Draws 2D quads sharing a texture and state in 1 draw; a clip given lies inside the
	//! current target and is not empty
	virtual void drawQuads2D(const ITexture* texture, const S3DVertex* quads, u32 count,
			const core::rect<s32>* clip, bool alpha, bool alphaChannel) = 0;

	void drawQuad2D(const ITexture* texture, const core::rect<s32>& dest, const core::rect<f32>& uv,
			const SColor* colors, const core::rect<s32>* clip, bool alpha, bool alphaChannel)
	{
		if (!dest.isValid())
			return;

		//! A quad wholly inside the clip draws without it, one wholly outside not at all
		core::rect<s32> area;
		if (clip)
		{
			if (!clipArea(*clip, area))
				return;
			core::rect<s32> visible = dest;
			visible.clipAgainst(area);
			if (visible.getWidth() <= 0 || visible.getHeight() <= 0)
				return;
			clip = visible == dest ? nullptr : &area;
		}

		const f32 x0 = (f32)dest.UpperLeftCorner.X, y0 = (f32)dest.UpperLeftCorner.Y;
		const f32 x1 = (f32)dest.LowerRightCorner.X, y1 = (f32)dest.LowerRightCorner.Y;
		const S3DVertex quad[4] = {
			S3DVertex(x0, y0, 0, 0, 0, 1, colors[0], uv.UpperLeftCorner.X, uv.UpperLeftCorner.Y),
			S3DVertex(x1, y0, 0, 0, 0, 1, colors[1], uv.LowerRightCorner.X, uv.UpperLeftCorner.Y),
			S3DVertex(x1, y1, 0, 0, 0, 1, colors[2], uv.LowerRightCorner.X, uv.LowerRightCorner.Y),
			S3DVertex(x0, y1, 0, 0, 0, 1, colors[3], uv.UpperLeftCorner.X, uv.LowerRightCorner.Y) };
		queueQuads2D(texture, quad, 1, clip, alpha, alphaChannel);
	}

	const SMaterial& material2D() const
	{
		return this->OverrideMaterial2DEnabled ? this->OverrideMaterial2D : this->InitMaterial2D;
	}

	//! The clip within the current target into area; false when nothing of it is left
	bool clipArea(const core::rect<s32>& clip, core::rect<s32>& area) const
	{
		const core::dimension2d<u32>& target = this->getCurrentRenderTargetSize();
		area = core::rect<s32>(0, 0, (s32)target.Width, (s32)target.Height);
		area.clipAgainst(clip);
		return area.getWidth() > 0 && area.getHeight() > 0;
	}

	//! Quads of a 2D batch, reused between draws
	std::vector<S3DVertex> BatchQuads;
	//! The quads waiting to join, of 1 texture and state, and those being drawn
	std::vector<S3DVertex> JoinedQuads, FlushedQuads;
	const ITexture* JoinedTexture = nullptr;
	core::rect<s32> JoinedClip;
	bool JoinedClipped = false, JoinedAlpha = false, JoinedAlphaChannel = false;
};


//! Transforms, 2D drawing as quads, the fixed pipeline's constants and the prebuilt programs
template <class TRenderer, class TProgram>
class CDriverCommon : public CDriver2D<CNullDriver>
{
public:
	CDriverCommon(io::IFileSystem* io, const core::dimension2d<u32>& screenSize) :
			CDriver2D<CNullDriver>(io, screenSize)
	{
		//! Pooled meshes leave their chunks after 100 frames unused
		HWBufferIdleFrames = 100;
		//! A renderer per built-in type, in enum order
		for (u32 i = 0; i <= (u32)EMT_ONETEXTURE_BLEND; ++i)
			addAndDropMaterialRenderer(new CDriverMaterialRenderer(
					blendFor((E_MATERIAL_TYPE)i) != 0));
	}

	void setTransform(E_TRANSFORMATION_STATE state, const core::matrix4& mat) IRR_OVERRIDE
	{
		if (state == ETS_VIEW || state == ETS_PROJECTION)
			ViewProjectionStale = true;

		Matrices[state] = mat;
	}

	//! Texture matrices are the material's, whatever setTransform was given
	const core::matrix4& getTransform(E_TRANSFORMATION_STATE state) const IRR_OVERRIDE
	{
		return state < ETS_TEXTURE_0 ? Matrices[state] :
				Material.getTextureMatrix(state - ETS_TEXTURE_0);
	}

	const wchar_t* getName() const IRR_OVERRIDE { return Name.c_str(); }
	ECOLOR_FORMAT getColorFormat() const IRR_OVERRIDE { return ECF_R8G8B8; }

	bool queryFeature(E_VIDEO_DRIVER_FEATURE feature) const IRR_OVERRIDE
	{
		switch (feature)
		{
		case EVDF_TEXTURE_NPOT:
		case EVDF_TEXTURE_NSQUARE:
		case EVDF_VERTEX_BUFFER_OBJECT:
		case EVDF_TEXTURE_2D_ARRAY:
		case EVDF_SHADER_SKINNING:
			return true;
		//! GLSL only with prebuilt programs
		case EVDF_ARB_GLSL:
			return !Programs.empty();
		default:
			return false;
		}
	}

	bool addPrecompiledShader(const c8* name, const void* vertexProgram, u32 vertexSize,
			const void* fragmentProgram, u32 fragmentSize, u32 vertexTypes) IRR_OVERRIDE
	{
		if (!name || !vertexProgram || !fragmentProgram || !vertexSize || !fragmentSize)
			return false;

		//! A name registered again keeps its first program
		for (u32 i = 0; i < Programs.size(); ++i)
			if (Programs[i]->Name == name)
				return true;

		const c8* vertex = (const c8*)vertexProgram;
		const c8* fragment = (const c8*)fragmentProgram;
		TProgram* program = new TProgram();
		program->Name = name;
		program->VertexStage.assign(vertex, strnlen(vertex, vertexSize));
		program->FragmentStage.assign(fragment, strnlen(fragment, fragmentSize));
		program->VertexTypes = vertexTypes;
		Programs.push_back(program);
		return true;
	}

	void setPrecompiledConstant(u32 id, bool value) IRR_OVERRIDE { setGameConstant(id, value, 0); }

	void setPrecompiledConstant(u32 id, f32 value) IRR_OVERRIDE
	{
		u32 bits;
		memcpy(&bits, &value, sizeof(bits));
		setGameConstant(id, bits, 1);
	}

	void setPrecompiledConstant(u32 id, s32 value) IRR_OVERRIDE
	{ setGameConstant(id, (u32)value, 2); }

	void setMaterial(const SMaterial& material) IRR_OVERRIDE
	{
		Material = material;
		OverrideMaterial.apply(Material);

		ShaderRenderer = Material.MaterialType < ShaderMaterials.size() ?
				ShaderMaterials[Material.MaterialType] : nullptr;
		//! Culling both sides draws nothing
		MaterialVisible = !(Material.BackfaceCulling && Material.FrontfaceCulling);
		if (ShaderRenderer)
			ShaderRenderer->OnSetMaterial(Material, Material, true, ShaderRenderer);
	}

	void setViewPort(const core::rect<s32>& area, bool clipToRenderTarget = true) IRR_OVERRIDE
	{
		core::rect<s32> vp = area;
		const core::dimension2d<u32>& target = getCurrentRenderTargetSize();
		if (clipToRenderTarget)
			vp.clipAgainst(core::rect<s32>(0, 0, (s32)target.Width, (s32)target.Height));
		if (vp.getWidth() <= 0 || vp.getHeight() <= 0)
			return;
		flush2D();
		ViewPort = vp;
		applyViewPort(vp);
	}

	void OnResize(const core::dimension2d<u32>& size) IRR_OVERRIDE
	{
		CNullDriver::OnResize(size);
		resetViewPort();
	}

	void removeTexture(ITexture* texture) IRR_OVERRIDE
	{
		flush2D();
		CNullDriver::removeTexture(texture);
	}

	//! Picks a built program by the source's first line "//SHADER:<name>"
	s32 addHighLevelShaderMaterial(const c8* vertexShaderProgram, const c8*, E_VERTEX_SHADER_TYPE,
			const c8*, const c8*, E_PIXEL_SHADER_TYPE, const c8*, const c8*, E_GEOMETRY_SHADER_TYPE,
			scene::E_PRIMITIVE_TYPE, scene::E_PRIMITIVE_TYPE, u32,
			IShaderConstantSetCallBack* callback,
			E_MATERIAL_TYPE baseMaterial, s32 userData) IRR_OVERRIDE
	{
		static constexpr c8 marker[] = "//SHADER:";
		const u32 markerLength = sizeof(marker) - 1;
		if (!vertexShaderProgram || strncmp(vertexShaderProgram, marker, markerLength) != 0)
		{
			os::Printer::log("A shader reached the driver without a program name", ELL_ERROR);
			return -1;
		}

		const c8* from = vertexShaderProgram + markerLength;
		const std::string wanted(from, strcspn(from, "\r\n"));
		u32 index = 0;
		while (index < Programs.size() && Programs[index]->Name != wanted)
			++index;
		if (index == Programs.size())
		{
			os::Printer::log("No program was built for the shader", wanted.c_str(), ELL_ERROR);
			return -1;
		}
		TProgram* program = Programs[index];
		if (!program->Made && !(program->Made = makeProgram(program)))
		{
			os::Printer::log("Could not make the program", wanted.c_str(), ELL_ERROR);
			return -1;
		}
		os::Printer::log("Shader material built from the program", wanted.c_str(), ELL_INFORMATION);

		TRenderer* renderer = newShaderRenderer(index, callback, baseMaterial, userData);
		for (u32 t = 0; t <= (u32)EVT_STANDARD_PACKED; ++t)
			if (program->VertexTypes >> t & 1)
				renderer->prebuild((E_VERTEX_TYPE)t);
		const s32 type = addMaterialRenderer(renderer);
		renderer->drop();
		if (type < 0)
			return -1;
		while (ShaderMaterials.size() <= (u32)type)
			ShaderMaterials.push_back(nullptr);
		ShaderMaterials[(u32)type] = renderer;
		return type;
	}

	//! Line lists go as draw3DLine draws them, triangle lists to drawTriangleList
	void drawVertexPrimitiveList(const void* vertices, u32 vertexCount, const void* indexList,
			u32 primitiveCount, E_VERTEX_TYPE vType = EVT_STANDARD,
			scene::E_PRIMITIVE_TYPE pType = scene::EPT_TRIANGLES,
			E_INDEX_TYPE iType = EIT_16BIT) IRR_OVERRIDE
	{
		if (!primitiveCount || !vertexCount || !checkPrimitiveCount(primitiveCount))
			return;
		flush2D();
		CNullDriver::drawVertexPrimitiveList(vertices, vertexCount, indexList, primitiveCount,
				vType, pType, iType);
		if (!vertices || !indexList || !MaterialVisible)
			return;
		if (pType == scene::EPT_LINES)
			drawLineList(vertices, vertexCount, indexList, primitiveCount, vType, iType);
		else if (pType == scene::EPT_TRIANGLES)
			drawTriangleList(vertices, vertexCount, indexList, primitiveCount * 3, vType, iType);
	}

	//! Held lines go in 1 draw while they are of 1 kind: lines or triangles
	void draw3DLine(const core::vector3df& start, const core::vector3df& end,
			SColor color = SColor(255, 255, 255, 255)) IRR_OVERRIDE
	{
		if (start == end)
			return;
		S3DVertex line[4];
		const u32 count = lineVertices(start, end, color, line);
		const u32 kind = count == 4 ? 1 : 0;
		if (kind != LineBatchKind)
			drawLineBatch();
		LineBatchKind = kind;
		//! A quad as 2 triangles, so that the quads of many lines make 1 list
		static constexpr u8 order[6] = { 0, 1, 2, 2, 1, 3 };
		for (u32 i = 0; i < (count == 4 ? 6 : 2); ++i)
			LineBatch.push_back(line[order[i]]);
		if (!HoldLines)
			drawLineBatch();
	}

	//! The 12 edges in 1 draw
	void draw3DBox(const core::aabbox3d<f32>& box,
			SColor color = SColor(255, 255, 255, 255)) IRR_OVERRIDE
	{
		HoldLines = true;
		CNullDriver::draw3DBox(box, color);
		HoldLines = false;
		drawLineBatch();
	}

	//! Triangle lists: static ones always, others as CNullDriver decides
	bool isHardwareBufferRecommend(const scene::IMeshBuffer* mb) IRR_OVERRIDE
	{
		if (!mb || mb->getPrimitiveType() != scene::EPT_TRIANGLES)
			return false;

		//! Static meshes go into the shared buffers
		if (mb->getHardwareMappingHint_Vertex() == scene::EHM_STATIC &&
				mb->getHardwareMappingHint_Index() == scene::EHM_STATIC)
			return true;

		return CNullDriver::isHardwareBufferRecommend(mb);
	}

	//! Binds the state only when the vertex layout changes; prefetches buffers 4 ahead and their
	//! links 2 ahead
	void drawMeshBuffers(const scene::IMeshBuffer* const* buffers, u32 count) IRR_OVERRIDE
	{
		flush2D();
		u32 bound = ~0u;
		for (u32 i = 0; i < count; ++i)
		{
			//! A draw reads into a buffer's second line and up to 3 lines of its link
			if (i + 4 < count)
			{
				__builtin_prefetch(buffers[i + 4]);
				__builtin_prefetch((const u8*)buffers[i + 4] + 32);
			}
			if (i + 2 < count && buffers[i + 2])
				if (const u8* next = static_cast<const u8*>(buffers[i + 2]->getHWBuffer()))
					for (u32 line = 0; line < 3 * 64; line += 64)
						__builtin_prefetch(next + line);

			//! A buffer linked here already skips the checks of getBufferLink
			SHWBufferLink* link = buffers[i] ?
					static_cast<SHWBufferLink*>(buffers[i]->getHWBuffer()) : nullptr;
			if (!link || link->Owner != this)
				link = getBufferLink(buffers[i]);
			if (link)
				drawLink(link, bound);
			else
			{
				CNullDriver::drawMeshBuffer(buffers[i]);
				bound = ~0u;
			}
		}
	}

protected:
	//! Whether a texture of this size can be made: of some size and within the limit
	bool fitsTexture(const core::dimension2du& size) const
	{
		const core::dimension2du largest = getMaxTextureSize();
		return size.Width && size.Height && size.Width <= largest.Width &&
				size.Height <= largest.Height;
	}

	//! Draws a link, binding the state first unless bound is its vertex layout; bound is the
	//! layout bound last, ~0u for none
	virtual void drawLink(SHWBufferLink* link, u32& bound) = 0;

	void drawHardwareBuffer(SHWBufferLink* link) IRR_OVERRIDE
	{
		flush2D();
		u32 bound = ~0u;
		drawLink(link, bound);
	}

	//! Makes a program's stages from the functions of the library it names; false if the program
	//! cannot draw or the driver takes none
	virtual bool makeProgram(TProgram* program)
	{
		return false;
	}

	//! A renderer for the program at index
	virtual TRenderer* newShaderRenderer(u32 index, IShaderConstantSetCallBack* callback,
			E_MATERIAL_TYPE base, s32 userData) = 0;

	//! Sets a constant of the precompiled programs by its 4 bytes and type: 0 bool, 1 float, 2 int
	void setGameConstant(u32 id, u32 bits, u32 type)
	{
		if (id < 16)
			return;
		const u32 index = id - 16;
		if (index < GameConstants.size() && GameConstants[index].Bits == bits &&
				GameConstants[index].Type == type)
			return;
		while (GameConstants.size() <= index)
			GameConstants.push_back({ 0, 0 });
		GameConstants[index] = { bits, type };
		gameConstantsChanged();
	}

	//! The programs take the new values of GameConstants from their next use
	virtual void gameConstantsChanged() = 0;

	//! Sets the viewport of the pass under way, leaving ViewPort as is
	virtual void applyViewPort(const core::rect<s32>& area) = 0;

	//! A render target switch or a resize makes the whole target the viewport
	void resetViewPort()
	{
		const core::dimension2d<u32>& target = getCurrentRenderTargetSize();
		setViewPort(core::rect<s32>(0, 0, (s32)target.Width, (s32)target.Height));
	}

	//! Links a mesh buffer to GPU buffers and lists it for ageing; static meshes go into the shared
	//! pools
	template <class TStore>
	SHWBufferLink* createMeshLink(CDriverMeshBuffers<TStore, SHWBufferLink>& meshes,
			const scene::IMeshBuffer* mb)
	{
		auto* link = new typename CDriverMeshBuffers<TStore, SHWBufferLink>::SLink(mb);
		link->Shared = mb->getHardwareMappingHint_Vertex() == scene::EHM_STATIC &&
				mb->getHardwareMappingHint_Index() == scene::EHM_STATIC;
		if (!meshes.update(link))
		{
			//! Freed here: not in HWBufferList yet
			meshes.release(link);
			delete link;
			return nullptr;
		}
		link->listPosition = HWBufferList.insert(HWBufferList.end(), link);
		return link;
	}

	//! Brings a mesh buffer up to date for a draw into the open pass; false when nothing is drawn
	template <class TStore>
	bool meshToDraw(CDriverMeshBuffers<TStore, SHWBufferLink>& meshes,
			typename CDriverMeshBuffers<TStore, SHWBufferLink>::SLink* link, bool encoding)
	{
		//! A frame that draws nothing still keeps the mesh, as it does on OpenGL
		link->LastUsed = 0;
		link->AgedAt = HWBufferFrame;
		if (!encoding || !link->Vertices || !(link->Indices || link->Quads || link->Streamed) ||
				!MaterialVisible || !meshes.update(link))
			return false;
		PrimitivesDrawn += link->IndexCount / 3;
		return true;
	}

	//! A line list goes segment by segment as draw3DLine draws, each in its first vertex's colour
	void drawLineList(const void* vertices, u32 vertexCount, const void* indexList,
			u32 primitiveCount, E_VERTEX_TYPE vType, E_INDEX_TYPE iType)
	{
		const u32 stride = getVertexPitchFromType(vType);
		HoldLines = true;
		for (u32 i = 0; i < primitiveCount * 2; i += 2)
		{
			u32 ends[2];
			for (u32 e = 0; e < 2; ++e)
				ends[e] = iType == EIT_32BIT ?
						((const u32*)indexList)[i + e] : ((const u16*)indexList)[i + e];
			if (ends[0] >= vertexCount || ends[1] >= vertexCount)
				continue;
			const S3DVertex* from = (const S3DVertex*)(const void*)((const u8*)vertices +
					ends[0] * stride);
			const S3DVertex* to = (const S3DVertex*)(const void*)((const u8*)vertices +
					ends[1] * stride);
			draw3DLine(from->Pos, to->Pos, from->Color);
		}
		HoldLines = false;
		drawLineBatch();
	}

	//! A line's vertices with the current material: its 2 ends, or a fixed pixel width quad
	//! clipped at the near plane when thicker than 1 pixel; returns how many
	u32 lineVertices(const core::vector3df& start, const core::vector3df& end,
			SColor color, S3DVertex* vertices) const
	{
		const core::dimension2d<s32> viewport = ViewPort.getSize();
		return driverLineVertices(Matrices[ETS_PROJECTION],
				Matrices[ETS_VIEW] * Matrices[ETS_WORLD], Material.Thickness,
				(f32)viewport.Width, (f32)viewport.Height, getDriverType() == EDT_OGLES2, start,
				end, color, vertices);
	}

	//! Draws lines, or triangles of lines thicker than 1 pixel, in 1 draw: in their colours
	//! without a texture, blended, depth tested and fogged as the current material
	virtual void drawLines(const S3DVertex* vertices, u32 count, bool triangles) = 0;

	void drawLineBatch()
	{
		flush2D();
		if (!LineBatch.empty())
			drawLines(LineBatch.data(), (u32)LineBatch.size(), LineBatchKind != 0);
		LineBatch.clear();
	}

	//! Draws an indexed triangle list with the current material
	virtual void drawTriangleList(const void* vertices, u32 vertexCount, const void* indexList,
			u32 indexCount, E_VERTEX_TYPE vType, E_INDEX_TYPE iType) = 0;

	//! Pixels to clip space of the render target, origin top left
	core::matrix4 ortho2D() const
	{
		return driverOrtho2D(getCurrentRenderTargetSize());
	}

	//! Matrices of a 3D draw with the current material
	SDriverUniforms fixedUniforms()
	{
		if (ViewProjectionStale)
		{
			ViewProjection.setbyproduct_nocheck(Matrices[ETS_PROJECTION], Matrices[ETS_VIEW]);
			ViewProjectionStale = false;
		}

		return driverFixedUniforms(ViewProjection, Matrices[ETS_VIEW], Matrices[ETS_WORLD]);
	}

	//! Fog and alpha test of a 3D draw with the current material, drawn as the given built-in type
	SDriverFog fixedFog(E_MATERIAL_TYPE type) const
	{
		return driverFixedFog(type, Material, FogColor, FogStart, FogEnd);
	}

	//! Blend state of a 3D draw with the current material, drawn as the given built-in type
	u32 blendState(E_MATERIAL_TYPE type) const
	{
		return driverBlend(type, Material, !CurrentRenderTarget);
	}

	//! Depth function of the material; beyond ECFN_NEVER it tests less or equal
	u32 depthCompare() const
	{
		return driverDepthCompare(Material);
	}

	//! A disabled test writes no depth either
	bool depthWrite() const
	{
		return depthCompare() != (u32)ECFN_DISABLED && getWriteZBuffer(Material);
	}

	//! Culled side as MTL::CullMode and VkCullModeFlagBits number it: 0 none, 1 front, 2 back
	u32 cullMode() const
	{
		return Material.BackfaceCulling ? 2 : (Material.FrontfaceCulling ? 1 : 0);
	}

	std::wstring Name;
	SMaterial Material;
	//! False while the material culls both sides
	bool MaterialVisible = true;
	core::matrix4 Matrices[ETS_COUNT];
	//! Projection times view, recomputed when either changes
	core::matrix4 ViewProjection;
	bool ViewProjectionStale = true;
	//! Prebuilt programs, the renderers of their materials by type, and the current material's
	std::vector<TProgram*> Programs;
	std::vector<TRenderer*> ShaderMaterials;
	TRenderer* ShaderRenderer = nullptr;
	//! The precompiled programs' constants from id 16, as setGameConstant takes them
	struct SGameConstant
	{
		u32 Bits;
		u32 Type;
	};
	std::vector<SGameConstant> GameConstants;
	//! Lines for 1 draw and their kind, 1 for triangles; draw3DLine holds them while HoldLines
	std::vector<S3DVertex> LineBatch;
	u32 LineBatchKind = 0;
	bool HoldLines = false;
};

} // end namespace irr::video

#endif
