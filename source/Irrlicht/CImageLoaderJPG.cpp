// Copyright (C) 2026 Maksym H.
// Copyright (C) 2002-2012 Nikolaus Gebhardt
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in irrlicht.h

#include "CImageLoaderJPG.h"

#ifdef _IRR_COMPILE_WITH_JPG_LOADER_

#include "IReadFile.h"
#include "IMemoryReadFile.h"
#include "CImage.h"
#include "CColorConverter.h"
#include "os.h"
#include <memory>
#include <string>
#ifdef _IRR_COMPILE_WITH_IMAGEIO_
#include <ImageIO/ImageIO.h>
#endif

namespace irr
{
namespace video
{

//! constructor
CImageLoaderJPG::CImageLoaderJPG()
{
	#ifdef _DEBUG
	setDebugName("CImageLoaderJPG");
	#endif
}



//! destructor
CImageLoaderJPG::~CImageLoaderJPG()
{
}



//! returns true if the file maybe is able to be loaded by this class
//! based on the file extension (e.g. ".tga")
bool CImageLoaderJPG::isALoadableFileExtension(const io::path& filename) const
{
	return core::hasFileExtension ( filename, "jpg", "jpeg" );
}


#if defined(_IRR_COMPILE_WITH_LIBJPEG_) || defined(_IRR_COMPILE_WITH_IMAGEIO_)
//! A file cut short decodes whole with the rest grey, so a few hundred bytes could claim 64 MB;
//! a whole file has the end marker after its last scan, so looking from the end finds it at once
static bool isWhole(const u8* p, size_t size)
{
	for (size_t i = size - 1; i-- > 0;)
	{
		if (p[i] == 0xFF && p[i + 1] == 0xD9)
			return true;
		if (p[i] == 0xFF && p[i + 1] == 0xDA)
			return false;
	}
	return false;
}
#endif

#ifdef _IRR_COMPILE_WITH_LIBJPEG_

    // struct for handling jpeg errors
    struct irr_jpeg_error_mgr
    {
        // public jpeg error fields
        struct jpeg_error_mgr pub;

        // for longjmp, to return to caller on a fatal error
        jmp_buf setjmp_buffer;

        // for having access to the filename when printing the error messages
        const io::path* filename;
    };

void CImageLoaderJPG::error_exit (j_common_ptr cinfo)
{
	// unfortunately we need to use a goto rather than throwing an exception
	// as gcc crashes under linux crashes when using throw from within
	// extern c code

	// Always display the message
	(*cinfo->err->output_message) (cinfo);

	// cinfo->err really points to a irr_error_mgr struct
	irr_jpeg_error_mgr *myerr = (irr_jpeg_error_mgr*) cinfo->err;

	longjmp(myerr->setjmp_buffer, 1);
}


void CImageLoaderJPG::output_message(j_common_ptr cinfo)
{
	// display the error message.
	c8 temp1[JMSG_LENGTH_MAX];
	(*cinfo->err->format_message)(cinfo, temp1);
	std::string errMsg("JPEG FATAL ERROR in ");

	irr_jpeg_error_mgr* myerr = (irr_jpeg_error_mgr*)cinfo->err;
	errMsg += myerr->filename->c_str();
	os::Printer::log(errMsg.c_str(),temp1, ELL_ERROR);
}

//! Each scan costs a full pass over the image, so files with endless empty scans stop at 100
static void limit_scans(j_common_ptr cinfo)
{
	if (((j_decompress_ptr)cinfo)->input_scan_number <= 100)
		return;
	irr_jpeg_error_mgr* err = (irr_jpeg_error_mgr*)cinfo->err;
	os::Printer::log("Too many JPEG scans in file", *err->filename, ELL_ERROR);
	longjmp(err->setjmp_buffer, 1);
}
#endif // _IRR_COMPILE_WITH_LIBJPEG_

#ifdef _IRR_COMPILE_WITH_IMAGEIO_
//! 8-bit RGB with an unused fourth byte into BGRA
static void rgbx_bgra(const u8* __restrict s, u8* __restrict o, u32 n)
{
	for (u32 i = 0; i < n; i++, s += 4, o += 4)
	{
		o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255;
	}
}

//! Grey spread over BGRA
static void grey_bgra(const u8* __restrict s, u8* __restrict o, u32 n)
{
	for (u32 i = 0; i < n; i++, o += 4)
	{
		o[0] = o[1] = o[2] = s[i]; o[3] = 255;
	}
}

//! Releases an object of Core Foundation or Core Graphics on every way out
struct CFReleaser
{
	void operator()(CFTypeRef object) const { CFRelease(object); }
};
using CFOwner = std::unique_ptr<const void, CFReleaser>;

//! Decodes into 32-bit pixels drawn in the picture's own colour space, so no colour matching changes
//! them; grey keeps its space until spread over the channels, CMYK and the rest are matched to sRGB
static IImage* loadImageIO(io::IReadFile* file)
{
	const long size = file->getSize();
	if (size < 3)
		return 0;

	CFMutableDataRef bytes = CFDataCreateMutable(0, size);
	const CFOwner bytesOwner(bytes);
	CFDataSetLength(bytes, size);
	u8* const d = CFDataGetMutableBytePtr(bytes);
	// ImageIO reads whatever format it finds in the bytes, so only JPEG goes in
	const bool jpeg = file->read(d, size) == (size_t)size && !memcmp(d, "\xFF\xD8\xFF", 3) &&
			isWhole(d, size);
	CGImageSourceRef source = jpeg ? CGImageSourceCreateWithData(bytes, 0) : 0;
	CGImageRef picture = source ? CGImageSourceCreateImageAtIndex(source, 0, 0) : 0;
	const CFOwner sourceOwner(source), pictureOwner(picture);
	if (!picture)
	{
		os::Printer::log("ImageIO could not decode the JPEG", file->getFileName(), ELL_ERROR);
		return 0;
	}

	const core::dimension2du dim((u32)CGImageGetWidth(picture), (u32)CGImageGetHeight(picture));
	if (!checkImageDimensions(dim.Width, dim.Height) ||
			!IImage::checkDataSizeLimit(IImage::getDataSizeFromFormat(ECF_A8R8G8B8, dim.Width, dim.Height)))
	{
		os::Printer::log("Image dimensions too large in file", file->getFileName(), ELL_ERROR);
		return 0;
	}
	CGColorSpaceRef space = CGImageGetColorSpace(picture);
	const CGColorSpaceModel model = space ? CGColorSpaceGetModel(space) : kCGColorSpaceModelUnknown;
	const bool rgb = model == kCGColorSpaceModelRGB, mono = model == kCGColorSpaceModelMonochrome;
	IImage* image = new CImage(ECF_A8R8G8B8, dim);

	// Most JPEGs come as 8-bit RGB with an unused fourth byte or as grey, taken as they are
	const size_t bits = CGImageGetBitsPerPixel(picture);
	size_t pitch = CGImageGetBytesPerRow(picture);
	const bool plain = CGImageGetBitsPerComponent(picture) == 8 &&
			(CGImageGetBitmapInfo(picture) & kCGBitmapByteOrderMask) == kCGBitmapByteOrderDefault &&
			((rgb && bits == 32 && CGImageGetAlphaInfo(picture) == kCGImageAlphaNoneSkipLast) ||
			(mono && bits == 8 && CGImageGetAlphaInfo(picture) == kCGImageAlphaNone));
	CFDataRef data = plain ? CGDataProviderCopyData(CGImageGetDataProvider(picture)) : 0;
	const CFOwner dataOwner(data);
	const u8* s = 0;
	if (data && (size_t)CFDataGetLength(data) >= pitch * (dim.Height - 1) + dim.Width * bits / 8)
		s = CFDataGetBytePtr(data);
	std::unique_ptr<u8[]> grey;
	if (!s)
	{
		// A scan ImageIO cannot decode draws nothing, so the pixels start black
		if (mono)
			grey.reset(new u8[dim.getArea()]());
		else
			image->fill(SColor(255, 0, 0, 0));
		pitch = mono ? dim.Width : image->getPitch();
		CGColorSpaceRef target = rgb || mono ? CGColorSpaceRetain(space) :
				CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		CGContextRef context = CGBitmapContextCreate(mono ? grey.get() : image->getData(),
				dim.Width, dim.Height, 8, pitch, target, mono ? (u32)kCGImageAlphaNone :
				(u32)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
		CGColorSpaceRelease(target);
		const CFOwner contextOwner(context);
		if (!context)
		{
			os::Printer::log("ImageIO could not draw the JPEG", file->getFileName(), ELL_ERROR);
			image->drop();
			return 0;
		}
		CGContextSetBlendMode(context, kCGBlendModeCopy);
		CGContextSetInterpolationQuality(context, kCGInterpolationNone);
		CGContextDrawImage(context, CGRectMake(0, 0, dim.Width, dim.Height), picture);
		if (!mono)
			return image;
		s = grey.get();
	}

	u8* o = (u8*)image->getData();
	for (u32 y = 0; y < dim.Height; y++, s += pitch, o += image->getPitch())
		rgb ? rgbx_bgra(s, o, dim.Width) : grey_bgra(s, o, dim.Width);
	return image;
}
#endif

//! returns true if the file maybe is able to be loaded by this class
bool CImageLoaderJPG::isALoadableFileFormat(io::IReadFile* file) const
{
	#if !defined(_IRR_COMPILE_WITH_LIBJPEG_) && !defined(_IRR_COMPILE_WITH_IMAGEIO_)
	return false;
	#else

	if (!(file && file->seek(0)))
		return false;
	unsigned char header[3];
	size_t headerLen = file->read(header, sizeof(header));
	return headerLen >= 3 && !memcmp(header, "\xFF\xD8\xFF", 3);
	#endif
}

//! creates a surface from the file
IImage* CImageLoaderJPG::loadImage(io::IReadFile* file) const
{
	#if defined(_IRR_COMPILE_WITH_IMAGEIO_)
	return file ? loadImageIO(file) : 0;
	#elif !defined(_IRR_COMPILE_WITH_LIBJPEG_)
	os::Printer::log("Can't load as not compiled with _IRR_COMPILE_WITH_LIBJPEG_", file->getFileName(), ELL_DEBUG);
	return 0;
	#else

	if (!file)
		return 0;

	const io::path& filename = file->getFileName();
	long fileSize = file->getSize();
	if ( fileSize < 3 )
		return 0;

	// Memory files, as all server media, are read in place
	std::unique_ptr<u8[]> copy;
	const u8* input;
	if (file->getType() == io::ERFT_MEMORY_READ_FILE)
		input = (const u8*)static_cast<io::IMemoryReadFile*>(file)->getBuffer();
	else
	{
		copy.reset(new u8[fileSize]);
		input = copy.get();
		if (file->read(copy.get(), fileSize) != (size_t)fileSize)
			return 0;
	}

	if (!isWhole(input, fileSize))
	{
		os::Printer::log("JPEG file is cut short", filename, ELL_ERROR);
		return 0;
	}

	// allocate and initialize JPEG decompression object
	struct jpeg_decompress_struct cinfo;
	struct irr_jpeg_error_mgr jerr;

	//We have to set up the error handler first, in case the initialization
	//step fails.  (Unlikely, but it could happen if you are out of memory.)
	//This routine fills in the contents of struct jerr, and returns jerr's
	//address which we place into the link field in cinfo.

	cinfo.err = jpeg_std_error(&jerr.pub);
	cinfo.err->error_exit = error_exit;
	cinfo.err->output_message = output_message;
	jerr.filename = &filename;

	// (volatile required due to setjmp)
	IImage* volatile image = 0;

	// compatibility fudge:
	// we need to use setjmp/longjmp for error handling as gcc-linux
	// crashes when throwing within external c code
	if (setjmp(jerr.setjmp_buffer))
	{
		// If we get here, the JPEG code has signaled an error.
		// We need to clean up the JPEG object and return.

		jpeg_destroy_decompress(&cinfo);

		if (image)
			image->drop();

		// return null pointer
		return 0;
	}

	// Now we can initialize the JPEG decompression object.
	jpeg_create_decompress(&cinfo);
	jpeg_progress_mgr progress = {limit_scans};
	cinfo.progress = &progress;

	// specify data source
	jpeg_mem_src(&cinfo, input, (unsigned long)fileSize);

	// Decodes JPG input from whatever source
	// Does everything AFTER jpeg_create_decompress
	// and BEFORE jpeg_destroy_decompress
	// Caller is responsible for arranging these + setting up cinfo

	// read file parameters with jpeg_read_header()
	jpeg_read_header(&cinfo, TRUE);

	const bool useCMYK = cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK;
#ifdef JCS_EXTENSIONS
	// libjpeg-turbo writes the pixels in the image's own byte order, alpha opaque
	cinfo.out_color_space = useCMYK ? JCS_CMYK : JCS_EXT_BGRA;
#else
	cinfo.out_color_space = useCMYK ? JCS_CMYK : JCS_RGB;
#endif

	// reject unreasonable sizes
	if (!checkImageDimensions(cinfo.image_width, cinfo.image_height))
		longjmp(jerr.setjmp_buffer, 1);

	// Get image data
	u32 width = cinfo.image_width;
	u32 height = cinfo.image_height;

	if (!IImage::checkDataSizeLimit(IImage::getDataSizeFromFormat(ECF_A8R8G8B8, width, height)))
	{
		os::Printer::log("Image dimensions too large in file", filename, ELL_ERROR);
		longjmp(jerr.setjmp_buffer, 1);
	}

	// Start decompressor
	jpeg_start_decompress(&cinfo);

	image = new CImage(ECF_A8R8G8B8, core::dimension2d<u32>(width, height));
	u32* pixel = (u32*)image->getData();
#ifdef JCS_EXTENSIONS
	while (!useCMYK && cinfo.output_scanline < cinfo.output_height)
	{
		JSAMPROW rows[16];
		const u32 n = core::min_(16u, height - cinfo.output_scanline);
		for (u32 i = 0; i < n; i++)
			rows[i] = (JSAMPROW)(pixel + (size_t)(cinfo.output_scanline + i) * width);
		jpeg_read_scanlines(&cinfo, rows, n);
	}
#endif
	// libjpeg frees the row itself, also on errors
	JSAMPARRAY row = (*cinfo.mem->alloc_sarray)((j_common_ptr)&cinfo, JPOOL_IMAGE,
			cinfo.output_width * cinfo.output_components, 1);

	// Here we use the library's state variable cinfo.output_scanline as the
	// loop counter, so that we don't have to keep track ourselves.
	while (cinfo.output_scanline < cinfo.output_height)
	{
		jpeg_read_scanlines(&cinfo, row, 1);
		const u8* p = row[0];
		if (useCMYK)
		{
			// Also works without K, but has more contrast with K multiplied in
			for (u32 x = 0; x < width; ++x, p += 4)
			{
				const f32 k = p[3] / 255.f;
				*pixel++ = 0xFF000000u | (u32)(p[0] * k) << 16 | (u32)(p[1] * k) << 8 |
						(u32)(p[2] * k);
			}
		}
		else
		{
			CColorConverter::convert_R8G8B8toA8R8G8B8(p, width, pixel);
			pixel += width;
		}
	}

	// Finish decompression

	jpeg_finish_decompress(&cinfo);

	// Release JPEG decompression object
	// This is an important step since it will release a good deal of memory.
	jpeg_destroy_decompress(&cinfo);

	return image;

	#endif
}



//! creates a loader which is able to load jpeg images
IImageLoader* createImageLoaderJPG()
{
	return new CImageLoaderJPG();
}

} // end namespace video
} // end namespace irr

#endif

