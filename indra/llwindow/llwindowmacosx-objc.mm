/**
 * @file llwindowmacosx-objc.mm
 * @brief Definition of functions shared between llwindowmacosx.cpp
 * and llwindowmacosx-objc.mm.
 *
 * $LicenseInfo:firstyear=2006&license=viewerlgpl$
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

#include <AppKit/AppKit.h>
#include <Cocoa/Cocoa.h>
#include <errno.h>
#include "llopenglview-objc.h"
#include "llwindowmacosx-objc.h"
#include "llwindowmacosxcontext-objc.h" // [Viewer Lab] getCGLContextObj
#include "llappdelegate-objc.h"

// <Luminous> Without HiDPI the surface is in points, and so is every size
// and place the viewer works in; right after the view is put in a window on
// a Retina display, AppKit's backing conversions still give the display's
// pixels, and the viewer laid itself out twice the window's size.
extern bool gHiDPISupport;
// </Luminous>

/*
 * These functions are broken out into a separate file because the
 * objective-C typedef for 'BOOL' conflicts with the one in
 * llcommon/stdtypes.h.  This makes it impossible to use the standard
 * linden headers with any objective-C++ source.
 */

int createNSApp(int argc, const char *argv[])
{
    return NSApplicationMain(argc, argv);
}

void setupCocoa()
{
    static bool inited = false;

    if(!inited)
    {
        @autoreleasepool {
            // The following prevents the Cocoa command line parser from trying to open 'unknown' arguements as documents.
            // ie. running './secondlife -set Language fr' would cause a pop-up saying can't open document 'fr'
            // when init'ing the Cocoa App window.
            [[NSUserDefaults standardUserDefaults] setObject:@"NO" forKey:@"NSTreatUnknownArgumentsAsOpen"];
        }

        inited = true;
    }
}

bool copyToPBoard(const unsigned short *str, unsigned int len)
{
    @autoreleasepool {
        NSPasteboard *pboard = [NSPasteboard generalPasteboard];
        [pboard clearContents];

        NSArray *contentsToPaste = [[[NSArray alloc] initWithObjects:[NSString stringWithCharacters:str length:len], nil] autorelease];
        return [pboard writeObjects:contentsToPaste];
    }
}

bool pasteBoardAvailable()
{
    NSArray *classArray = [NSArray arrayWithObject:[NSString class]];
    return [[NSPasteboard generalPasteboard] canReadObjectForClasses:classArray options:[NSDictionary dictionary]];
}

unsigned short *copyFromPBoard()
{
    @autoreleasepool {
        NSPasteboard *pboard = [NSPasteboard generalPasteboard];
        NSArray *classArray = [NSArray arrayWithObject:[NSString class]];
        NSString *str = NULL;
        BOOL ok = [pboard canReadObjectForClasses:classArray options:[NSDictionary dictionary]];
        if (ok)
        {
            NSArray *objToPaste = [pboard readObjectsForClasses:classArray options:[NSDictionary dictionary]];
            str = [objToPaste objectAtIndex:0];
        }
        NSUInteger str_len = [str length];
        unichar* temp = (unichar*)calloc(str_len+1, sizeof(unichar));
        [str getCharacters:temp range:NSMakeRange(0, str_len)];
        return temp;
    }
}

CursorRef createImageCursor(const char *fullpath, int hotspotX, int hotspotY)
{
    NSCursor *cursor = nil;
    @autoreleasepool {
        // extra retain on the NSCursor since we want it to live for the lifetime of the app.
        cursor =
        [[[NSCursor alloc]
          initWithImage:
              [[[NSImage alloc] initWithContentsOfFile:
                    [NSString stringWithUTF8String:fullpath]
               ] autorelease]
          hotSpot:NSMakePoint(hotspotX, hotspotY)
         ] retain];
    }

    return (CursorRef)cursor;
}

void setArrowCursor()
{
    NSCursor *cursor = [NSCursor arrowCursor];
    [NSCursor unhide];
    [cursor set];
}

void setIBeamCursor()
{
    NSCursor *cursor = [NSCursor IBeamCursor];
    [cursor set];
}

void setPointingHandCursor()
{
    NSCursor *cursor = [NSCursor pointingHandCursor];
    [cursor set];
}

void setCopyCursor()
{
    NSCursor *cursor = [NSCursor dragCopyCursor];
    [cursor set];
}

void setCrossCursor()
{
    NSCursor *cursor = [NSCursor crosshairCursor];
    [cursor set];
}

void setNotAllowedCursor()
{
    NSCursor *cursor = [NSCursor operationNotAllowedCursor];
    [cursor set];
}

void hideNSCursor()
{
    [NSCursor hide];
}

void showNSCursor()
{
    [NSCursor unhide];
}

#if LL_DARWIN
// For CGCursorIsVisible no replacement in modern API
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

bool isCGCursorVisible()
{
    return CGCursorIsVisible();
}

#if LL_DARWIN
#pragma clang diagnostic pop
#endif

void hideNSCursorTillMove(bool hide)
{
    [NSCursor setHiddenUntilMouseMoves:hide];
}

// This is currently unused, since we want all our cursors to persist for the life of the app, but I've included it for completeness.
OSErr releaseImageCursor(CursorRef ref)
{
    if( ref != NULL )
    {
        @autoreleasepool {
            NSCursor *cursor = (NSCursor*)ref;
            [cursor autorelease];
        }
    }
    else
    {
        return paramErr;
    }

    return noErr;
}

OSErr setImageCursor(CursorRef ref)
{
    if( ref != NULL )
    {
        @autoreleasepool {
            NSCursor *cursor = (NSCursor*)ref;
            [cursor set];
        }
    }
    else
    {
        return paramErr;
    }

    return noErr;
}

// Now for some unholy juggling between generic pointers and casting them to Obj-C objects!
// Note: things can get a bit hairy from here.  This is not for the faint of heart.

NSWindowRef createNSWindow(int x, int y, int width, int height)
{
    LLNSWindow *window = [[LLNSWindow alloc]initWithContentRect:NSMakeRect(x, y, width, height)
                                                      styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                                        backing:NSBackingStoreBuffered defer:NO];
    [window makeKeyAndOrderFront:nil];
    [window setAcceptsMouseMovedEvents:TRUE];
    [window setRestorable:FALSE]; // Viewer manages state from own settings
    return window;
}

// [Viewer Lab] The window's title from UTF-8; a string that is not valid UTF-8 leaves the title as it is and
// gives false.
bool setNSWindowTitle(NSWindowRef window, const char* title)
{
    @autoreleasepool {
        NSString* str = [NSString stringWithUTF8String:title];
        if (!str)
        {
            return false;
        }
        [(LLNSWindow*)window setTitle:str];
        return true;
    }
}

// [Viewer Lab] Whether the views made after this call get a CAMetalLayer; LLWindowMacOSX::createView calls it with the
// Metal backend before createOpenGLView.
void setOpenGLViewMetalLayer(bool use)
{
    [LLOpenGLView setUseMetalLayer:use];
}

GLViewRef createOpenGLView(NSWindowRef window, unsigned int samples, bool vsync)
{
    LLOpenGLView *glview = [[LLOpenGLView alloc]initWithFrame:[(LLNSWindow*)window frame] withSamples:samples andVsync:vsync];
    [(LLNSWindow*)window setContentView:glview];
    return glview;
}

// [Viewer Lab] The view's GL context and pixel format. LLWindowMacOSX::createContext calls this when the GL backend
// creates the device. If the context cannot be made, mContext stays NULL there and no dialog is shown, as
// when the init returned nil.
void createOpenGLContext(GLViewRef view, bool vsync)
{
    [(LLOpenGLView*)view createGLContextWithVsync:vsync];
}

void glSwapBuffers(void* context)
{
    [(NSOpenGLContext*)context flushBuffer];
}

CGLContextObj getCGLContextObj(GLViewRef view)
{
    return [(LLOpenGLView *)view getCGLContextObj];
}

CGLPixelFormatObj* getCGLPixelFormatObj(NSWindowRef window)
{
    LLOpenGLView *glview = [(LLNSWindow*)window contentView];
    return [glview getCGLPixelFormatObj];
}

unsigned long getVramSize(GLViewRef view)
{
    return [(LLOpenGLView *)view getVramSize];
}

// [Viewer Lab] AppKit makes a layer-backed view's layer in the next display cycle; the window's displayIfNeeded makes
// it now, as the Metal surface's metalLayerOf does when it finds none.
void makeOpenGLViewLayer(GLViewRef view)
{
    LLOpenGLView *glview = (LLOpenGLView *)view;
    if ([glview layer] == nil)
    {
        [[glview window] displayIfNeeded];
    }
}

float getDeviceUnitSize(GLViewRef view)
{
    // <Luminous/> points without HiDPI; [Viewer Lab] llConvertSizeToBacking also covers the view's CAMetalLayer
    return gHiDPISupport ? [(LLOpenGLView*)view llConvertSizeToBacking:NSMakeSize(1, 1)].width : 1.f;
}

// <Luminous> The backing scale of the screen the view's window is on, with HiDPI or without (the test override's when
// set): what getDeviceUnitSize would be with HiDPI on.
float getWindowBackingScale(GLViewRef view)
{
    return (float)[(LLOpenGLView*)view windowBackingScale];
}

CGRect getContentViewRect(NSWindowRef window)
{
    return [[(LLNSWindow*)window contentView] bounds];
}

CGRect getBackingViewRect(NSWindowRef window, GLViewRef view)
{
    NSRect bounds = [[(LLNSWindow*)window contentView] bounds];
    // <Luminous/> points without HiDPI; [Viewer Lab] llConvertRectToBacking also covers the view's CAMetalLayer
    return gHiDPISupport ? [(LLOpenGLView*)view llConvertRectToBacking:bounds] : bounds;
}

// [Viewer Lab] The golden hook's backing scale for a view with a CAMetalLayer (0 is off), on the main thread.
void setOpenGLViewTestBackingScale(GLViewRef view, float scale)
{
    [(LLOpenGLView*)view setTestBackingScale:scale];
}

void getWindowSize(NSWindowRef window, float* size)
{
    NSRect frame = [(LLNSWindow*)window frame];
    size[0] = frame.origin.x;
    size[1] = frame.origin.y;
    size[2] = frame.size.width;
    size[3] = frame.size.height;
}

void setWindowSize(NSWindowRef window, int width, int height)
{
    NSRect frame = [(LLNSWindow*)window frame];
    frame.size.width = width;
    frame.size.height = height;
    [(LLNSWindow*)window setFrame:frame display:TRUE];
}

void setWindowPos(NSWindowRef window, float* pos)
{
    NSPoint point;
    point.x = pos[0];
    point.y = pos[1];
    [(LLNSWindow*)window setFrameOrigin:point];
}

void getCursorPos(NSWindowRef window, float* pos)
{
    NSPoint mLoc;
    mLoc = [(LLNSWindow*)window mouseLocationOutsideOfEventStream];
    pos[0] = mLoc.x;
    pos[1] = mLoc.y;
}

// <Luminous> Left mouse downs and key downs waiting in the queue while the
// main loop is held up, taken off it unhandled: the positions of the clicks
// in the view's window, in backing pixels as the view reports its own
// (positions holds x, y pairs), and whether one of the keys was Esc. The
// run loop runs meanwhile in a mode of its own, so that no timer -- the
// main loop's own among them -- and no queue fires inside the render.
int takeHeldClicks(GLViewRef view, float* positions, int max_clicks, bool* escape)
{
    *escape = false;
    int clicks = 0;
    @autoreleasepool
    {
        NSEvent* event = nil;
        while ((event = [NSApp nextEventMatchingMask:(NSEventMaskLeftMouseDown | NSEventMaskKeyDown)
                                           untilDate:[NSDate distantPast]
                                              inMode:@"LuminousHeldInputMode"
                                             dequeue:YES]))
        {
            if ([event type] == NSEventTypeKeyDown)
            {
                if ([event keyCode] == 53) // Esc
                {
                    *escape = true;
                }
            }
            else if (clicks < max_clicks && [event window] == [(LLOpenGLView*)view window])
            {
                NSPoint point = gHiDPISupport ? [(LLOpenGLView*)view llConvertPointToBacking:[event locationInWindow]]
                                              : [event locationInWindow]; // <Luminous/> points without HiDPI; [Viewer Lab] llConvertPointToBacking
                positions[2 * clicks] = point.x;
                positions[2 * clicks + 1] = point.y;
                ++clicks;
            }
        }
    }
    return clicks;
}
// </Luminous>

void makeWindowOrderFront(NSWindowRef window)
{
    [(LLNSWindow*)window makeKeyAndOrderFront:nil];
}

void convertScreenToWindow(NSWindowRef window, float *coord)
{
    NSRect point = NSMakeRect(coord[0], coord[1], 0,0);
    point = [(LLNSWindow*)window convertRectFromScreen:point];
    coord[0] = point.origin.x;
    coord[1] = point.origin.y;
}

void convertRectToScreen(NSWindowRef window, float *coord)
{
    NSRect rect = NSMakeRect(coord[0], coord[1], coord[2], coord[3]);;
    rect = [(LLNSWindow*)window convertRectToScreen:rect];

    coord[0] = rect.origin.x;
    coord[1] = rect.origin.y;
    coord[2] = rect.size.width;
    coord[3] = rect.size.height;
}

void convertRectFromScreen(NSWindowRef window, float *coord)
{
    NSRect point = NSMakeRect(coord[0], coord[1], coord[2], coord[3]);
    point = [(LLNSWindow*)window convertRectFromScreen:point];

    coord[0] = point.origin.x;
    coord[1] = point.origin.y;
    coord[2] = point.size.width;
    coord[3] = point.size.height;
}

void convertWindowToScreen(NSWindowRef window, float *coord)
{
    NSRect rect = NSMakeRect(coord[0], coord[1], 0, 0);
    rect = [(LLNSWindow*)window convertRectToScreen:rect];

      coord[0] = rect.origin.x;
    coord[1] = [[NSScreen screens][0] frame].size.height - rect.origin.y;
}

void closeWindow(NSWindowRef window)
{
    [(LLNSWindow*)window close];
    [(LLNSWindow*)window release];
}

void removeGLView(GLViewRef view)
{
    [(LLOpenGLView*)view clearGLContext];
    [(LLOpenGLView*)view removeFromSuperview];
}

void setupInputWindow(NSWindowRef window, GLViewRef glview)
{
    [[(LLAppDelegate*)[NSApp delegate] inputView] setGLView:(LLOpenGLView*)glview];
}

void commitCurrentPreedit(GLViewRef glView)
{
    [(LLOpenGLView*)glView commitCurrentPreedit];
}

void allowDirectMarkedTextInput(bool allow, GLViewRef glView)
{
    [(LLOpenGLView*)glView allowMarkedTextInput:allow];
}

NSWindowRef getMainAppWindow()
{
    LLNSWindow *winRef = [(LLAppDelegate*)[[NSApplication sharedApplication] delegate] window];

    [winRef setAcceptsMouseMovedEvents:TRUE];
    return winRef;
}

// <Luminous> Whether macOS has the app active now, which the focus
// callbacks follow.
bool appIsActive()
{
    return [NSApp isActive];
}

// Whether no part of the window shows on any screen: covered by other
// windows, on another Space, minimised, or the display asleep (AppKit's
// NSWindowOcclusionStateVisible clear).
bool windowOccluded(NSWindowRef window)
{
    return window && !([(LLNSWindow*)window occlusionState] & NSWindowOcclusionStateVisible);
}
// </Luminous>

void makeFirstResponder(NSWindowRef window, GLViewRef view)
{
    [(LLNSWindow*)window makeFirstResponder:(LLOpenGLView*)view];
}

void requestUserAttention()
{
    [[NSApplication sharedApplication] requestUserAttention:NSInformationalRequest];
}

long showAlert(std::string text, std::string title, int type)
{
    long ret = 0;
    @autoreleasepool {
        NSAlert *alert = [[[NSAlert alloc] init] autorelease];

        [alert setMessageText:[NSString stringWithCString:title.c_str() encoding:[NSString defaultCStringEncoding]]];
        [alert setInformativeText:[NSString stringWithCString:text.c_str() encoding:[NSString defaultCStringEncoding]]];
        if (type == 0)
        {
            [alert addButtonWithTitle:@"Okay"];
        } else if (type == 1)
        {
            [alert addButtonWithTitle:@"Okay"];
            [alert addButtonWithTitle:@"Cancel"];
        } else if (type == 2)
        {
            [alert addButtonWithTitle:@"Yes"];
            [alert addButtonWithTitle:@"No"];
        }
        ret = [alert runModal];
    }

    if (ret == NSAlertFirstButtonReturn)
    {
        if (type == 1)
        {
            ret = 3;
        } else if (type == 2)
        {
            ret = 0;
        }
    } else if (ret == NSAlertSecondButtonReturn)
    {
        if (type == 0 || type == 1)
        {
            ret = 2;
        } else if (type == 2)
        {
            ret = 1;
        }
    }

    return ret;
}

/*
 GLViewRef getGLView()
 {
 return [(LLAppDelegate*)[[NSApplication sharedApplication] delegate] glview];
 }
 */

unsigned int getModifiers()
{
    return [NSEvent modifierFlags];
}

// <FS:CR> Set Window Title - sigh.
void setTitleCocoa(NSWindowRef window, const std::string &title)
{
    NSString *str = [NSString stringWithCString:title.c_str() encoding:[NSString defaultCStringEncoding]];
    [(LLNSWindow*)window setTitle:str];
}
// </FS:CR>
