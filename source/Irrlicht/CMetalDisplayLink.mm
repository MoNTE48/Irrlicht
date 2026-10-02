// Copyright (C) 2026 Maksym H.
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in Irrlicht.h

#include "IrrCompileConfig.h"

#ifdef _IRR_COMPILE_WITH_METAL_

#include "irrTypes.h"

#import <QuartzCore/QuartzCore.h>

namespace NS
{
	class Object;
}

namespace CA
{
	class MetalDrawable;
	class MetalLayer;
}

//! Owns a CAMetalDisplayLink and keeps the drawable of its latest update until a frame takes it
API_AVAILABLE(macos(14.0))
@interface CMetalDisplayLinkDelegate : NSObject <CAMetalDisplayLinkDelegate>
@property (nonatomic, retain) CAMetalDisplayLink* link;
@property (nonatomic, retain) id<CAMetalDrawable> drawable;
//! Whether a wait runs the run loop, which the next update stops
@property (nonatomic) bool waiting;
@end

@implementation CMetalDisplayLinkDelegate

@synthesize link = Link, drawable = Drawable, waiting = Waiting;

- (void)metalDisplayLink:(CAMetalDisplayLink*)link needsUpdate:(CAMetalDisplayLinkUpdate*)update
{
	self.drawable = update.drawable;
	if (self.waiting)
		CFRunLoopStop(CFRunLoopGetCurrent());
}

- (void)dealloc
{
	[self.link invalidate];
	self.link = nil;
	self.drawable = nil;
	[super dealloc];
}

@end

namespace irr::video
{

//! The functions below take only what createDisplayLink returned, which exists from macOS 14 on

API_AVAILABLE(macos(14.0)) void setDisplayLinkRate(NS::Object* link, f32 fps)
{
	CMetalDisplayLinkDelegate* delegate = (CMetalDisplayLinkDelegate*)link;
	delegate.link.preferredFrameRateRange = CAFrameRateRangeMake(fps, fps, fps);
}

API_AVAILABLE(macos(14.0)) void pauseDisplayLink(NS::Object* link, bool paused)
{
	CMetalDisplayLinkDelegate* delegate = (CMetalDisplayLinkDelegate*)link;
	if (paused)
	{
		delegate.link.paused = YES;
		delegate.link.delegate = nil;
		delegate.drawable = nil;
	}
	else
	{
		delegate.link.delegate = delegate;
		delegate.link.paused = NO;
	}
}

NS::Object* createDisplayLink(CA::MetalLayer* layer, f32 fps)
{
	if (@available(macOS 14.0, *))
	{
		CMetalDisplayLinkDelegate* delegate = [[CMetalDisplayLinkDelegate alloc] init];
		CAMetalDisplayLink* link =
				[[CAMetalDisplayLink alloc] initWithMetalLayer:(CAMetalLayer*)layer];
		delegate.link = link;
		[link release];
		delegate.link.delegate = delegate;
		setDisplayLinkRate((NS::Object*)delegate, fps);
		delegate.link.preferredFrameLatency = 1;
		[delegate.link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
		return (NS::Object*)delegate;
	}
	return nullptr;
}

API_AVAILABLE(macos(14.0)) void waitForDisplayLink(NS::Object* link)
{
	CMetalDisplayLinkDelegate* delegate = (CMetalDisplayLinkDelegate*)link;
	const CFTimeInterval deadline = CACurrentMediaTime() + 0.05;
	delegate.waiting = true;
	while (!delegate.drawable)
	{
		const CFTimeInterval left = deadline - CACurrentMediaTime();
		if (left <= 0.0 ||
				CFRunLoopRunInMode(kCFRunLoopDefaultMode, left, true) == kCFRunLoopRunFinished)
			break;
	}
	delegate.waiting = false;
}

API_AVAILABLE(macos(14.0)) CA::MetalDrawable* takeDisplayLinkDrawable(NS::Object* link)
{
	waitForDisplayLink(link);
	CMetalDisplayLinkDelegate* delegate = (CMetalDisplayLinkDelegate*)link;
	id<CAMetalDrawable> drawable = [delegate.drawable retain];
	delegate.drawable = nil;
	return (CA::MetalDrawable*)drawable;
}

} // end namespace irr::video

#endif // _IRR_COMPILE_WITH_METAL_
