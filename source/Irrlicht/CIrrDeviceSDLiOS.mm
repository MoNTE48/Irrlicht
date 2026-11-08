// Copyright (C) 2026 Maksym H.
// This file is part of the "Irrlicht Engine".
// For conditions of distribution and use, see copyright notice in Irrlicht.h

#include "IrrCompileConfig.h"

#if defined(_IRR_COMPILE_WITH_SDL_DEVICE_) && defined(_IRR_IOS_PLATFORM_)

#import <UIKit/UIKit.h>

namespace irr
{

//! UIKit's state of the app: 0 active, 1 inactive, 2 in the background; main thread only
long getApplicationState()
{
	return [UIApplication sharedApplication].applicationState;
}

} // end namespace irr

#endif // _IRR_COMPILE_WITH_SDL_DEVICE_ && _IRR_IOS_PLATFORM_
