// Copyright (C) 2002-2012 Nikolaus Gebhardt
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in irrlicht.h

#include "CImageWriterJPG.h"

#ifdef _IRR_COMPILE_WITH_JPG_WRITER_

#include "CColorConverter.h"
#include "IWriteFile.h"
#include "IImage.h"
#include "os.h"

#ifdef _IRR_COMPILE_WITH_LIBJPEG_
#include <stdio.h> // required for jpeglib.h
#include <setjmp.h>
extern "C"
{
	#include <jpeglib.h>
}


namespace irr
{
namespace video
{

// The size is unsigned long in libjpeg 8 and libjpeg-turbo, size_t since libjpeg 9
template <typename T> struct MemDestSize;
template <typename T> struct MemDestSize<void(j_compress_ptr, unsigned char**, T*)>
{
	using type = T;
};

// libjpeg has this struct's address since before setjmp, so the buffer and size it writes
// here stay in memory and keep their values after longjmp
struct irr_jpeg_write_mgr
{
	struct jpeg_error_mgr pub;
	jmp_buf setjmp_buffer;
	io::IWriteFile* file;
	unsigned char* buffer;
	MemDestSize<decltype(jpeg_mem_dest)>::type size;
};

// Returns to writeJPEGFile instead of the exit() of libjpeg
static void error_exit(j_common_ptr cinfo)
{
	(*cinfo->err->output_message)(cinfo);
	longjmp(((irr_jpeg_write_mgr*)cinfo->err)->setjmp_buffer, 1);
}

static void output_message(j_common_ptr cinfo)
{
	c8 message[JMSG_LENGTH_MAX];
	(*cinfo->err->format_message)(cinfo, message);
	os::Printer::log(message, ((irr_jpeg_write_mgr*)cinfo->err)->file->getFileName(), ELL_ERROR);
}


/* write_JPEG_memory: store JPEG compressed image into memory.
*/
static bool writeJPEGFile(io::IWriteFile* file, IImage* image, u32 quality)
{
	void (*format)(const void*, u32, void*) = 0;
	switch( image->getColorFormat () )
	{
		case ECF_R8G8B8:
			format = CColorConverter::convert_R8G8B8toR8G8B8;
			break;
		case ECF_A8R8G8B8:
			format = CColorConverter::convert_A8R8G8B8toR8G8B8;
			break;
		case ECF_A1R5G5B5:
			format = CColorConverter::convert_A1R5G5B5toB8G8R8;
			break;
		case ECF_R5G6B5:
			format = CColorConverter::convert_R5G6B5toR8G8B8;
			break;
		default:
			os::Printer::log("writeJPEGFile does not support image format", ColorFormatNames[image->getColorFormat()], ELL_WARNING);
			break;
	}

	// couldn't find a color converter
	if ( 0 == format )
		return false;

	const core::dimension2du dim = image->getDimension();

	struct jpeg_compress_struct cinfo;
	struct irr_jpeg_write_mgr jerr;
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = error_exit;
	jerr.pub.output_message = output_message;
	jerr.file = file;
	jerr.buffer = 0;
	jerr.size = 0;

	if (setjmp(jerr.setjmp_buffer))
	{
		// A grown buffer reaches jerr.buffer only in term_destination, the old one is freed
		if (jerr.buffer)
			(*cinfo.dest->term_destination)(&cinfo);
		jpeg_destroy_compress(&cinfo);
		free(jerr.buffer);
		return false;
	}

	jpeg_create_compress(&cinfo);
	jpeg_mem_dest(&cinfo, &jerr.buffer, &jerr.size);
	cinfo.image_width = dim.Width;
	cinfo.image_height = dim.Height;
	cinfo.input_components = 3;
	cinfo.in_color_space = JCS_RGB;

	jpeg_set_defaults(&cinfo);

	if ( 0 == quality )
		quality = 75;

	jpeg_set_quality(&cinfo, quality, TRUE);
	jpeg_start_compress(&cinfo, TRUE);

	// libjpeg frees the row itself, also on errors
	JSAMPARRAY row = (*cinfo.mem->alloc_sarray)((j_common_ptr)&cinfo, JPOOL_IMAGE,
			dim.Width * 3, 1);

	const u32 pitch = image->getPitch();
	u8* src = (u8*)image->getData();

	while (cinfo.next_scanline < cinfo.image_height)
	{
		// convert next line
		format( src, dim.Width, row[0] );
		src += pitch;
		jpeg_write_scanlines(&cinfo, row, 1);
	}

	/* Step 6: Finish compression */
	jpeg_finish_compress(&cinfo);

	/* Step 7: Destroy */
	jpeg_destroy_compress(&cinfo);

	const bool written = file->write(jerr.buffer, jerr.size) == jerr.size;
	free(jerr.buffer);
	return written;
}


} // namespace video
} // namespace irr

#endif // _IRR_COMPILE_WITH_LIBJPEG_

#ifdef _IRR_COMPILE_WITH_IMAGEIO_
#include "CImage.h"
#include <ImageIO/ImageIO.h>

namespace irr
{
namespace video
{

//! Encodes through ImageIO from 32-bit pixels tagged sRGB
static bool writeJPEGFile(io::IWriteFile* file, IImage* image, u32 quality)
{
	if (!CColorConverter::canConvertFormat(image->getColorFormat(), ECF_A8R8G8B8))
	{
		os::Printer::log("writeJPEGFile does not support image format",
				ColorFormatNames[image->getColorFormat()], ELL_WARNING);
		return false;
	}
	const core::dimension2du dim = image->getDimension();
	IImage* pixels = new CImage(ECF_A8R8G8B8, dim);
	image->copyTo(pixels);
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGDataProviderRef provider = CGDataProviderCreateWithData(0, pixels->getData(),
			pixels->getImageDataSizeInBytes(), 0);
	CGImageRef picture = CGImageCreate(dim.Width, dim.Height, 8, 32, pixels->getPitch(), space,
			kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, provider, 0, false,
			kCGRenderingIntentDefault);
	CGDataProviderRelease(provider);
	CGColorSpaceRelease(space);

	// libjpeg takes 0 as its default of 75 and caps the rest at 100
	const float level = (quality ? core::min_(quality, 100u) : 75u) / 100.f;
	CFNumberRef number = CFNumberCreate(0, kCFNumberFloatType, &level);
	const void* key = kCGImageDestinationLossyCompressionQuality;
	CFDictionaryRef options = CFDictionaryCreate(0, &key, (const void**)&number, 1,
			&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFRelease(number);

	CFMutableDataRef bytes = CFDataCreateMutable(0, 0);
	CGImageDestinationRef destination =
			CGImageDestinationCreateWithData(bytes, CFSTR("public.jpeg"), 1, 0);
	bool written = false;
	if (destination && picture)
	{
		CGImageDestinationAddImage(destination, picture, options);
		const size_t size =
				CGImageDestinationFinalize(destination) ? (size_t)CFDataGetLength(bytes) : 0;
		written = size && file->write(CFDataGetBytePtr(bytes), size) == size;
	}
	if (destination)
		CFRelease(destination);
	CFRelease(bytes);
	CFRelease(options);
	CGImageRelease(picture);
	pixels->drop();
	return written;
}

} // namespace video
} // namespace irr
#endif // _IRR_COMPILE_WITH_IMAGEIO_

namespace irr
{
namespace video
{

IImageWriter* createImageWriterJPG()
{
	return new CImageWriterJPG;
}

CImageWriterJPG::CImageWriterJPG()
{
#ifdef _DEBUG
	setDebugName("CImageWriterJPG");
#endif
}


bool CImageWriterJPG::isAWriteableFileExtension(const io::path& filename) const
{
	return core::hasFileExtension ( filename, "jpg", "jpeg" );
}


bool CImageWriterJPG::writeImage(io::IWriteFile *file, IImage *image, u32 quality) const
{
#if !defined(_IRR_COMPILE_WITH_LIBJPEG_) && !defined(_IRR_COMPILE_WITH_IMAGEIO_)
	return false;
#else
	return writeJPEGFile(file, image, quality);
#endif
}

} // namespace video
} // namespace irr

#endif

