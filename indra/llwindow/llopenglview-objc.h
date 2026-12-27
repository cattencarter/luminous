/**
 * @file llopenglview-objc.h
 * @brief Class interfaces for most of the Mac facing window functionality.
 *
 * $LicenseInfo:firstyear=2000&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#ifndef LLOpenGLView_H
#define LLOpenGLView_H

#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <CoreFoundation/CFBase.h>
#import <CoreFoundation/CFNumber.h>
#include <string>

@interface LLOpenGLView : NSView <NSTextInputClient>
{
    std::string mLastDraggedUrl;
    unsigned int mModifiers;
    float mMousePos[2];
    bool mHasMarkedText;
    unsigned int mMarkedTextLength;
    bool mMarkedTextAllowed;
    bool mSimulatedRightClick;
    // [Viewer Lab] The golden hook's backing scale for a view with a CAMetalLayer; 0 is off.
    float mTestBackingScale;
}
- (id) initWithSamples:(NSUInteger)samples;
- (id) initWithSamples:(NSUInteger)samples andVsync:(BOOL)vsync;
- (id) initWithFrame:(NSRect)frame withSamples:(NSUInteger)samples andVsync:(BOOL)vsync;

- (void)commitCurrentPreedit;

// [Viewer Lab] llConvertSizeToBacking:, llConvertRectToBacking:, llConvertPointToBacking:
// The viewer's conversions to backing pixels. Once the view has its CAMetalLayer they scale by the backing scale with
// RenderHiDPI (or the test override) and by 1 without it; before that they are AppKit's convert*ToBacking: methods.
- (NSSize) llConvertSizeToBacking:(NSSize)size;
- (NSRect) llConvertRectToBacking:(NSRect)rect;
- (NSPoint) llConvertPointToBacking:(NSPoint)point;

// <Luminous> windowBackingScale
// The backing scale the view would have with RenderHiDPI on: the test override's when set, else the window's. The
// bridge's getWindowBackingScale calls it.
- (CGFloat) windowBackingScale;

// [Viewer Lab] setTestBackingScale:
// The golden hook's backing scale for a view with a CAMetalLayer, in place of the window's (0 is off), for a Mac
// with only a 1x display; then AppKit's calls on a screen change (viewDidChangeBackingProperties,
// windowDidChangeScreen:). Main thread. The bridge's setOpenGLViewTestBackingScale calls it.
- (void) setTestBackingScale:(float)scale;

- (void) allowMarkedTextInput:(bool)allowed;

@end

@interface LLUserInputWindow : NSPanel

@end

@interface LLNonInlineTextView : NSTextView
{
    LLOpenGLView *glview;
    unichar mKeyPressed;
}

- (void) setGLView:(LLOpenGLView*)view;

@end

@interface LLNSWindow : NSWindow

@end

@interface NSScreen (PointConversion)

/*
 Returns the screen where the mouse resides
 */
+ (NSScreen *)currentScreenForMouseLocation;

@end

#endif
