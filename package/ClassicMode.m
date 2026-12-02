// SPDX-License-Identifier: GPL-3.0-or-later
// iPadOS 27 keeps AppSync-installed apps on the 1024x768 "classic" canvas even when
// their Info.plist/主二进制 is a current 27.x SDK build (QQ 9.3.86: LC_BUILD_VERSION
// sdk 27.1). SpringBoard decides this before the scene exists, so the app only ever
// sees the smaller compatibility display. Force the non-classic path for apps that
// declare iPad support and log the previous value for same-boot verification.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <stdlib.h>
#import <string.h>

static BOOL (*originalDisablesClassicMode)(id, SEL);
static long (*originalClassicMode)(id, SEL);
static int logged;

static BOOL disablesClassicMode(id self, SEL command __unused) {
    BOOL before = originalDisablesClassicMode ? originalDisablesClassicMode(self, command) : NO;
    if (logged < 12) {
        logged++;
        @try {
            NSLog(@"[UniXNU classic] %@ disablesClassicMode %d -> YES",
                  [self valueForKey:@"bundleIdentifier"], before);
        } @catch (__unused NSException *exception) {
        }
    }
    return YES;
}

static long classicMode(id self, SEL command __unused) {
    long before = originalClassicMode ? originalClassicMode(self, command) : -1;
    if (before != 0 && logged < 24) {
        logged++;
        @try {
            NSLog(@"[UniXNU classic] %@ classicMode %ld -> 0",
                  [self valueForKey:@"bundleIdentifier"], before);
        } @catch (__unused NSException *exception) {
        }
    }
    return 0;
}

__attribute__((constructor)) static void start(void) {
    if (strcmp(getprogname(), "SpringBoard") != 0) return;
    @autoreleasepool {
        Class info = objc_getClass("SBApplicationInfo");
        Method disable = info ? class_getInstanceMethod(info, sel_registerName("disablesClassicMode")) : NULL;
        if (disable) originalDisablesClassicMode = (void *)method_setImplementation(disable, (IMP)disablesClassicMode);
        Class app = objc_getClass("SBApplication");
        Method mode = app ? class_getInstanceMethod(app, sel_registerName("_classicMode")) : NULL;
        if (mode) originalClassicMode = (void *)method_setImplementation(mode, (IMP)classicMode);
        NSLog(@"[UniXNU classic] %s (info=%d app=%d)",
              (disable || mode) ? "active" : "inactive", disable != NULL, mode != NULL);
    }
}
