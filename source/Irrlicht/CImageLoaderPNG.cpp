// Copyright (C) 2026 Maksym H.
// Copyright (C) 2002-2012 Nikolaus Gebhardt
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in irrlicht.h

#include "CImageLoaderPNG.h"

#ifdef _IRR_COMPILE_WITH_PNG_LOADER_

#include "CImage.h"
#include "IReadFile.h"
#include "os.h"
#include "irrString.h"
#include "IMemoryReadFile.h"
#include "zlib.h"
#include <memory>
#include <new>

namespace irr
{
namespace video
{

//! returns true if the file maybe is able to be loaded by this class
//! based on the file extension (e.g. ".tga")
bool CImageLoaderPng::isALoadableFileExtension(const io::path& filename) const
{
	return core::hasFileExtension ( filename, "png" );
}


//! returns true if the file maybe is able to be loaded by this class
bool CImageLoaderPng::isALoadableFileFormat(io::IReadFile* file) const
{
	if (!file)
		return false;

	u8 buffer[8];
	// Read the first few bytes of the PNG file
	if (file->read(buffer, 8) != 8)
		return false;

	// Check if it really is a PNG file
	return !memcmp(buffer, "\x89PNG\r\n\x1a\n", 8);
}


static u32 be32(const u8* p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

// Samples in a pixel of each colour type, 0 for the ones PNG has not
static constexpr u8 channels[7] = {1, 0, 3, 1, 2, 0, 4};

// Adam7 passes: first column and row, then the steps between them; the first entry is the whole
// image of a file that is not interlaced
static constexpr u8 adam7[8][4] = {{0, 0, 1, 1}, {0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8},
	{2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};

// What the chunks say about the image
struct PngInfo
{
	u32 w, h, maxv; // maxv: the largest sample
	int depth, ct, npal = 0;
	bool interlaced, alpha, plte = false, trns = false, srgb = false;
	u8 pal[256 * 4] = {}; // RGBA
	unsigned key[3] = {}; // the colour tRNS makes transparent
	u8 key16[6]; // the same as in the image data
	u32 gamma = 0, sbits = 0; // 0 without gAMA, sBIT
	const u8 *idat = 0, *end; // the first IDAT chunk, the chunk the file ends at
};

// What libpng reads, the same; the file ends at the first broken chunk and past the image data only
// IDAT chunks matter, so some files libpng refuses are read too
static bool png_read_chunks(const u8* d, size_t size, PngInfo& p)
{
	if (size < 8 || memcmp(d, "\x89PNG\r\n\x1a\n", 8))
		return false;
	for (int i = 0; i < 256; i++)
		p.pal[i * 4 + 3] = 255; // unless tRNS says otherwise
	int depth = 0, ct = 0;
	bool ihdr = false, bkgd = false;
	for (size_t pos = 8; ; )
	{
		p.end = d + pos;
		if (pos + 12 > size || be32(d + pos) > size - pos - 12)
			break;
		const u32 len = be32(d + pos);
		const u8 *type = d + pos + 4, *body = d + pos + 8;
		const auto is = [type](const char* name) { return !memcmp(type, name, 4); };
		const bool critical = !(type[0] & 32);
		const bool crc = crc32(crc32(0, type, 4), body, len) == be32(body + len);
		pos += 12 + (size_t)len;
		if (!ihdr && !is("IHDR"))
		{
			if (critical)
				return false;
			continue;
		}
		if (!ihdr)
		{
			// 13 bytes, methods 0 and depths 1 to 16 that suit the colour type
			if (len != 13 || !crc)
				return false;
			p.w = be32(body);
			p.h = be32(body + 4);
			depth = p.depth = body[8];
			ct = p.ct = body[9];
			if (!p.w || !p.h || body[10] || body[11] || body[12] > 1 || ct > 6 || !channels[ct] ||
					(depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) ||
					(depth < 8 && ct != 0 && ct != 3) || (depth == 16 && ct == 3))
				return false;
			p.interlaced = body[12];
			p.maxv = (1u << depth) - 1;
			ihdr = true;
			continue;
		}
		// IEND and a critical chunk with a bad CRC end the file, but libpng takes PLTE of a
		// non-palette image; an ancillary chunk with a bad CRC is skipped
		if (is("IEND") || (!crc && critical && !(is("PLTE") && ct != 3)))
			break;
		if (is("IDAT") && !p.idat)
			p.idat = type - 4;
		if (p.idat || (!crc && !critical))
			continue;
		if (is("PLTE"))
		{
			// libpng skips one that does not suit the image, in RGB images one after tRNS or bKGD
			if (p.plte || !len || len > 256 * 3 || len % 3 || (ct != 3 && (p.trns || bkgd)) ||
					!(ct & 2))
				continue;
			p.plte = true;
			// libpng drops the entries a palette image cannot use
			p.npal = core::min_(len / 3, ct == 3 ? p.maxv + 1 : 256u);
			for (int i = 0; i < p.npal; i++)
				memcpy(p.pal + i * 4, body + i * 3, 3);
		}
		else if (is("tRNS"))
		{
			// The first one that suits the image, after PLTE in a palette image
			if (p.trns)
				continue;
			if (ct == 3 && p.plte && len && (int)len <= p.npal)
			{
				for (u32 i = 0; i < len; i++)
					p.pal[i * 4 + 3] = body[i];
			}
			else if ((ct == 0 && len == 2) || (ct == 2 && len == 6))
			{
				// A key above the largest sample is kept, its high bits ignored below 16 bits
				for (u32 i = 0; i < len / 2; i++)
					p.key[i] = body[i * 2 + 1] | body[i * 2] << 8;
				memcpy(p.key16, body, len);
			}
			else
				continue;
			p.trns = true;
		}
		else if (is("bKGD"))
			bkgd |= (ct == 2 || ct == 6) && len == 6 &&
					(depth == 16 || !(body[0] | body[2] | body[4]));
		else if (critical)
			return false; // a second IHDR or an unknown critical chunk
		else if (p.plte)
			continue; // gAMA, sRGB and sBIT count only before PLTE, the first good one of each
		else if (is("gAMA") && len == 4 && !p.gamma && be32(body) <= 0x7fffffff)
			p.gamma = be32(body);
		else if (is("sRGB") && len == 1 && body[0] <= 3)
			p.srgb = true;
		else if (is("sBIT") && !p.sbits && len == (ct == 3 ? 3u : channels[ct]))
		{
			bool good = true;
			for (u32 i = 0; i < len; i++)
				good &= body[i] && body[i] <= (ct == 3 ? 8 : depth);
			if (good)
				p.sbits = ct & 2 ? core::max_(body[0], body[1], body[2]) : body[0];
		}
	}
	p.alpha = ct == 4 || ct == 6 || p.trns;
	return p.idat && (ct != 3 || p.plte);
}

// x: the row after its filter byte, p: the row above (zeros for the first)
// B: bytes a pixel, a and c: the left and the upper left pixel
template <int B>
static bool unfilter(int type, u8* x, const u8* p, size_t n)
{
	int a[B] = {}, c[B] = {};
	switch (type)
	{
	case 0:
		break;
	case 1:
		for (size_t i = 0; i < n; i += B)
			for (int k = 0; k < B; k++)
				a[k] = x[i + k] += a[k];
		break;
	case 2:
		for (size_t i = 0; i < n; i++)
			x[i] += p[i];
		break;
	case 3:
		for (size_t i = 0; i < n; i += B)
			for (int k = 0; k < B; k++)
				a[k] = x[i + k] += (a[k] + p[i + k]) >> 1;
		break;
	case 4:
		for (size_t i = 0; i < n; i += B)
			for (int k = 0; k < B; k++)
			{
				const int b = p[i + k], pa = abs(b - c[k]), pb = abs(a[k] - c[k]);
				const int pc = abs(a[k] + b - 2 * c[k]);
				a[k] = x[i + k] += pa <= pb && pa <= pc ? a[k] : pb <= pc ? b : c[k];
				c[k] = b;
			}
		break;
	default:
		return false;
	}
	return true;
}

// Gray or palette samples of D bits, the first in the high bits of a byte, as N bytes of the table
template <int D, int N>
static void expand(const u8* x, const u8* lut, u8* o, u32 n)
{
	for (u32 i = 0; i < n; x++)
		for (int k = 8 - D; k >= 0 && i < n; k -= D, i++, o += N)
			memcpy(o, lut + (*x >> k & ((1 << D) - 1)) * 4, N);
}

// Gray with alpha into BGRA
static void gray_alpha(const u8* __restrict x, u8* __restrict o, u32 n)
{
	for (u32 i = 0; i < n; i++, x += 2, o += 4)
	{
		o[0] = o[1] = o[2] = x[0];
		o[3] = x[1];
	}
}

// RGB into BGRA, the key colour transparent
static void rgb_key(const u8* __restrict x, u8* __restrict o, u32 n, u8 r, u8 g, u8 b)
{
	for (u32 i = 0; i < n; i++, x += 3, o += 4)
	{
		o[0] = x[2]; o[1] = x[1]; o[2] = x[0];
		o[3] = x[0] == r && x[1] == g && x[2] == b ? 0 : 255;
	}
}

// The image as libpng gives it, BGRA with alpha, else RGB, inflated and converted row by row
static bool png_decode(const PngInfo& p, u8* out)
{
	const u32 w = p.w, h = p.h, maxv = p.maxv;
	const int depth = p.depth, ct = p.ct;
	const bool alpha = p.alpha;
	// As libpng, colours are corrected by 2.2 times the gamma of sRGB, gAMA or 0.45455 unless that
	// is within 5 % of 1; gAMA counts as a fraction only below 128
	const double gd = p.gamma * .00001;
	const u32 fg = p.srgb || !p.gamma ? 45455 : (u32)floor((gd < 128 ? gd * 100000 : gd) + .5);
	const bool gamma = fg >= 1000 && fg <= 10000000 &&
			fabs(floor((double)fg * 220000 / 100000 + .5) - 100000) > 5000;
	const int correction = gamma ? (int)floor(1e15 / 220000 / fg + .5) : 100000;
	const bool gamma8 = gamma && depth < 16 && abs(correction - 100000) > 5000;
	u8 g8[256], g16[2048];
	for (int v = 0; gamma8 && v < 256; v++)
		g8[v] = v && v < 255 ? (u8)floor(255 * pow(v / 255., correction * .00001) + .5) : v;
	// 16-bit samples are corrected before the low byte goes, on their top 11 bits or as few as sBIT
	// keeps, down to 8
	const int shift = p.sbits ? core::clamp(16 - (int)p.sbits, 5, 8) : 5;
	const int gamma16 = gamma && depth == 16 ? (int)floor(1e10 / correction + .5) : 0;
	const u32 top = (1u << (16 - shift)) - 1;
	for (u32 i = 0, at = 0; gamma16 && i < 256; i++)
	{
		const u32 v = i * 257 + 128;
		const u32 bound = i < 255 ?
				(u32)floor(65535 * pow(v / 65535., gamma16 * .00001) + .5) : 65535;
		for (const u32 end = (bound * top + 32768) / 65535 + 1; at < end; at++)
			g16[at] = (u8)i;
	}
	const bool il = p.interlaced;
	const size_t bpp = (channels[ct] * depth + 7) / 8;
	bool (*const unfilter_row)(int, u8*, const u8*, size_t) = bpp == 1 ? unfilter<1> :
			bpp == 2 ? unfilter<2> : bpp == 3 ? unfilter<3> : bpp == 4 ? unfilter<4> :
			bpp == 6 ? unfilter<6> : unfilter<8>;
	void (*const expand_row)(const u8*, const u8*, u8*, u32) =
			depth == 1 ? (alpha ? expand<1, 4> : expand<1, 3>) :
			depth == 2 ? (alpha ? expand<2, 4> : expand<2, 3>) :
			depth == 4 ? (alpha ? expand<4, 4> : expand<4, 3>) :
			alpha ? expand<8, 4> : expand<8, 3>;
	const size_t stride = ((size_t)w * channels[ct] * depth + 7) / 8;
	// Rows are inflated up to 128 KB at a time behind the row above them
	const size_t space = (size_t)core::max_<u64>(core::min_<u64>((u64)(stride + 1) * h, 131072),
			stride + 1);
	const size_t bytes = stride + 1 + space + (il ? (size_t)w * 4 : 0);
	std::unique_ptr<u8[]> buffer(new (std::nothrow) u8[bytes]);
	if (!buffer)
		return false;
	u8* const above = buffer.get();
	u8* const row = above + stride + 1 + space;
	u8 lut[256 * 4];
	for (unsigned v = 0; depth < 16 && v <= maxv && (ct == 0 || ct == 3); v++)
	{
		const u8* c = p.pal + v * 4;
		const u8 g = v * (255 / maxv);
		const u8 gray[4] = {g, g, g, (u8)(p.trns && v == (p.key[0] & maxv) ? 0 : 255)};
		if (ct == 0)
			c = gray;
		const u8 bgra[4] = {c[2], c[1], c[0], c[3]};
		memcpy(lut + v * 4, alpha ? bgra : c, 4);
	}
	// inflateEnd on every return
	struct Inflate : z_stream
	{
		~Inflate() { inflateEnd(this); }
	} zs = {};
	if (inflateInit(&zs) != Z_OK)
		return false;
	// The IDAT chunks one after another, wherever they are, 8 KB at a time
	const u8 *chunk = p.idat, *next = 0;
	size_t rest = 0;
	const auto feed = [&]() {
		while (!rest)
		{
			if (chunk >= p.end)
				return false;
			if (!memcmp(chunk + 4, "IDAT", 4))
				rest = be32(chunk);
			next = chunk + 8;
			chunk += 12 + be32(chunk);
		}
		zs.next_in = (Bytef*)next;
		zs.avail_in = (uInt)core::min_<size_t>(rest, 8192);
		next += zs.avail_in;
		rest -= zs.avail_in;
		return true;
	};
	// Each row is unfiltered, then converted into the image, or into a row placed pixel by pixel
	// when interlaced
	const size_t px = alpha ? 4 : 3;
	for (int pass = il; pass < (il ? 8 : 1); pass++)
	{
		const u8* const step = adam7[pass];
		const u32 x0 = step[0], y0 = step[1], dx = step[2], dy = step[3];
		const u32 pw = (w + dx - 1 - x0) / dx, ph = (h + dy - 1 - y0) / dy;
		const size_t ps = ((size_t)pw * channels[ct] * depth + 7) / 8;
		// The row above the first one of a pass is zeros
		memset(above, 0, ps + 1);
		u8* r = above + ps + 2;
		for (u32 y = 0, left = 0; pw && y < ph; y++, left--, r += ps + 1)
		{
			if (!left)
			{
				if (y)
					memcpy(above, r - ps - 2, ps + 1);
				left = (u32)core::min_<size_t>(ph - y, space / (ps + 1));
				r = above + ps + 2;
				zs.next_out = r - 1;
				zs.avail_out = (uInt)(left * (ps + 1));
				while (zs.avail_out)
				{
					if (!zs.avail_in && !feed())
						return false;
					const int z = inflate(&zs, Z_NO_FLUSH);
					if (z != Z_OK && !(z == Z_STREAM_END && !zs.avail_out))
						return false;
				}
			}
			if (!unfilter_row(r[-1], r, r - ps - 1, ps))
				return false;
			const u8* x = r;
			u8* const start = il ? row : out + (size_t)y * w * px;
			u8* o = start;
			switch (depth == 16 ? 16 : ct)
			{
			case 16: // the high byte of each sample, the key colour matched on all 16 bits
				for (u32 i = 0; i < pw; i++, x += bpp, o += px)
				{
					u8 red = x[0], green = x[ct & 2 ? 2 : 0], blue = x[ct & 2 ? 4 : 0];
					if (gamma16)
					{
						red = g16[(red << 8 | x[1]) >> shift];
						green = g16[(green << 8 | x[ct & 2 ? 3 : 1]) >> shift];
						blue = g16[(blue << 8 | x[ct & 2 ? 5 : 1]) >> shift];
					}
					const u8 a = ct & 4 ? x[bpp - 2] : p.trns && !memcmp(x, p.key16, bpp) ? 0 : 255;
					if (alpha)
					{
						o[0] = blue; o[1] = green; o[2] = red; o[3] = a;
					}
					else
					{
						o[0] = red; o[1] = green; o[2] = blue;
					}
				}
				break;
			case 6:
				for (u32 i = 0; i < pw; i++, x += 4, o += 4)
				{
					o[0] = x[2]; o[1] = x[1]; o[2] = x[0]; o[3] = x[3];
				}
				break;
			case 4:
				gray_alpha(x, o, pw);
				break;
			case 2:
				if (!p.trns)
				{
					memcpy(o, x, (size_t)pw * 3);
					break;
				}
				rgb_key(x, o, pw, p.key[0] & 255, p.key[1] & 255, p.key[2] & 255);
				break;
			default: // gray or palette through a table in output order
				expand_row(x, lut, o, pw);
			}
			for (u8* c = start; gamma8 && c < start + (size_t)pw * px; c += px)
			{
				c[0] = g8[c[0]];
				c[1] = g8[c[1]];
				c[2] = g8[c[2]];
			}
			u8* const line = out + ((size_t)(y0 + y * dy) * w + x0) * px;
			for (u32 i = 0; il && alpha && i < pw; i++)
				memcpy(line + (size_t)i * dx * 4, row + i * 4, 4);
			for (u32 i = 0; il && !alpha && i < pw; i++)
				memcpy(line + (size_t)i * dx * 3, row + i * 3, 3);
		}
	}
	return true;
}


// load in the image data
IImage* CImageLoaderPng::loadImage(io::IReadFile* file) const
{
	if (!file)
		return 0;

	// A memory file is read in place, any other one copied
	const long size = file->getSize();
	std::unique_ptr<u8[]> copy;
	const u8* d = 0;
	if (file->getType() == io::ERFT_MEMORY_READ_FILE)
		d = static_cast<const u8*>(static_cast<io::IMemoryReadFile*>(file)->getBuffer());
	else if (size > 0)
	{
		copy.reset(new (std::nothrow) u8[size]);
		if (copy && file->read(copy.get(), size) == (size_t)size)
			d = copy.get();
	}
	PngInfo png;
	if (!d || !png_read_chunks(d, size, png))
	{
		os::Printer::log("Could not read the PNG", file->getFileName(), ELL_ERROR);
		return 0;
	}
	const ECOLOR_FORMAT format = png.alpha ? ECF_A8R8G8B8 : ECF_R8G8B8;
	if (!checkImageDimensions(png.w, png.h) ||
			!IImage::checkDataSizeLimit(IImage::getDataSizeFromFormat(format, png.w, png.h)))
	{
		os::Printer::log("Image dimensions too large in file", file->getFileName(), ELL_ERROR);
		return 0;
	}
	IImage* image = new CImage(format, core::dimension2du(png.w, png.h));
	if (png_decode(png, static_cast<u8*>(image->getData())))
		return image;
	image->drop();
	os::Printer::log("Could not decode the PNG", file->getFileName(), ELL_ERROR);
	return 0;
}


IImageLoader* createImageLoaderPNG()
{
	return new CImageLoaderPng();
}


}// end namespace irr
}//end namespace video

#endif

