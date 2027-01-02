/* The game plays in landscape, the launcher stays as the player holds it (app_main.c,
 * bb_ios_start_game). A black window that allows only landscape covers the launcher first and the
 * scene turns under it, so the launcher's page is never seen sideways; the game's window then
 * opens over it at the landscape size, and SDL's window refuses portrait (SDL_HINT_ORIENTATIONS). */
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void runtime_audio_set_background(int muted);
void bb_app_set_backgrounded(int bg);
void bb_app_wake_foreground(void);
__attribute__((weak)) void bbgpu_flush_caches(void);
__attribute__((weak)) void bb_tex_layer_retry_pending_uploads(void);

/* Empty CADisplayLink target providing a ProMotion preferredFrameRateRange hint. */
@interface BBDisplayRateHint : NSObject
- (void)tick:(CADisplayLink *)link;
@end

@implementation BBDisplayRateHint
- (void)tick:(CADisplayLink *)link {
    (void)link;
}
@end

static CADisplayLink *display_rate_link;
static BBDisplayRateHint *display_rate_target;
static id display_rate_deactivate_obs;
static id display_rate_activate_obs;

static id audio_bg_enter_obs;
static id audio_bg_leave_obs;
static id audio_bg_activate_obs;
static id app_terminate_obs;

/* Opt-in BB_IOS_KEEP_AWAKE=1 keeps the screen awake (idleTimerDisabled=YES) on the launcher
 * or in-game so overnight device runs never sleep. Complete no-op when unset or not "1". */
__attribute__((constructor)) static void install_keep_awake_observer(void) {
    const char *env = getenv("BB_IOS_KEEP_AWAKE");
    if (!env || strcmp(env, "1") != 0) return;
    static BOOL logged = NO;
    void (^apply)(NSNotification *) = ^(NSNotification *note) {
        (void)note;
        UIApplication.sharedApplication.idleTimerDisabled = YES;
        if (!logged) {
            logged = YES;
            printf("iOS PoC: keep-awake enabled (idleTimerDisabled=YES)\n");
            fflush(stdout);
        }
    };
    [NSNotificationCenter.defaultCenter addObserverForName:UISceneDidActivateNotification
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:apply];
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:apply];
}

/* Flush unwritten Metal binary archive entries off the main thread when backgrounded.
 * A serial queue ensures rapid background transitions queue a follow-up flush rather than
 * dropping pipelines compiled between requests; Flush() returns immediately when clean. */
static void schedule_bg_cache_flush(void) {
    if (!bbgpu_flush_caches) return;
    static dispatch_queue_t flush_queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        flush_queue = dispatch_queue_create("org.bloodborne-native.pso-flush", attr);
    });
    __block _Atomic(UIBackgroundTaskIdentifier) bg_task = UIBackgroundTaskInvalid;
    UIBackgroundTaskIdentifier task = [UIApplication.sharedApplication
        beginBackgroundTaskWithName:@"bb-pso-flush"
                  expirationHandler:^{
                      UIBackgroundTaskIdentifier id_to_end =
                          atomic_exchange(&bg_task, UIBackgroundTaskInvalid);
                      if (id_to_end != UIBackgroundTaskInvalid) {
                          [UIApplication.sharedApplication endBackgroundTask:id_to_end];
                      }
                  }];
    atomic_store(&bg_task, task);
    dispatch_async(flush_queue, ^{
        bbgpu_flush_caches();
        UIBackgroundTaskIdentifier id_to_end = atomic_exchange(&bg_task, UIBackgroundTaskInvalid);
        if (id_to_end != UIBackgroundTaskInvalid) {
            [UIApplication.sharedApplication endBackgroundTask:id_to_end];
        }
    });
}

/* Mute/pause SDL audio output and flush the pipeline archive while the scene is in the background. */
void bb_ios_install_audio_bg_observers(void) {
    NSCAssert(NSThread.isMainThread, @"bb_ios_install_audio_bg_observers must run on the main thread");
    if (audio_bg_enter_obs || audio_bg_leave_obs) return;
    audio_bg_enter_obs = [NSNotificationCenter.defaultCenter
        addObserverForName:UISceneDidEnterBackgroundNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    bb_app_set_backgrounded(1);
                    runtime_audio_set_background(1);
                    schedule_bg_cache_flush();
                }];
    audio_bg_leave_obs = [NSNotificationCenter.defaultCenter
        addObserverForName:UISceneWillEnterForegroundNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    runtime_audio_set_background(0);
                    bb_app_set_backgrounded(0);
                    if (bb_tex_layer_retry_pending_uploads) {
                        bb_tex_layer_retry_pending_uploads();
                    }
                }];
    audio_bg_activate_obs = [NSNotificationCenter.defaultCenter
        addObserverForName:UISceneDidActivateNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    if (bb_tex_layer_retry_pending_uploads) {
                        bb_tex_layer_retry_pending_uploads();
                    }
                }];
    app_terminate_obs = [NSNotificationCenter.defaultCenter
        addObserverForName:UIApplicationWillTerminateNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    runtime_audio_set_background(0);
                    bb_app_wake_foreground();
                }];
}

/* Request a ProMotion refresh-rate range via CADisplayLink without holding Metal drawables.
 * hz <= 0 disables the hint. Must be called on the main thread. */
void bb_ios_set_display_hz(int hz) {
    NSCAssert(NSThread.isMainThread, @"bb_ios_set_display_hz must run on the main thread");
    if (display_rate_link) {
        [display_rate_link invalidate];
        display_rate_link = nil;
    }
    if (display_rate_deactivate_obs) {
        [NSNotificationCenter.defaultCenter removeObserver:display_rate_deactivate_obs];
        display_rate_deactivate_obs = nil;
    }
    if (display_rate_activate_obs) {
        [NSNotificationCenter.defaultCenter removeObserver:display_rate_activate_obs];
        display_rate_activate_obs = nil;
    }
    if (hz <= 0) {
        printf("iOS PoC: display refresh hint disabled\n");
        return;
    }
    if (!display_rate_target) display_rate_target = [BBDisplayRateHint new];
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:display_rate_target selector:@selector(tick:)];
    float lo = 30.0f, hi = 60.0f, pref = 30.0f;
    if (hz <= 30) {
        // 30 Hz divides 60 Hz evenly; capping at 60 avoids unnecessary 120 Hz ramp-up.
        lo = 30.0f; hi = 60.0f; pref = 30.0f;
    } else if (hz <= 40) {
        // 40 Hz divides 120 Hz evenly (3x) and does NOT divide 60 Hz (1.5x), so ProMotion must
        // allow 120 Hz for stutter-free 25.0 ms frame spacing.
        lo = 40.0f; hi = 120.0f; pref = 40.0f;
    } else if (hz <= 60) {
        // Prefer 60 Hz steady state while allowing a 120 Hz (8.3 ms) slot to recover on a slipped
        // frame instead of dropping to 33.3 ms.
        lo = 60.0f; hi = 120.0f; pref = 60.0f;
    } else {
        lo = (float)hz; hi = 120.0f; pref = (float)hz;
    }
    if (@available(iOS 15.0, *)) {
        link.preferredFrameRateRange = CAFrameRateRangeMake(lo, hi, pref);
    }
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    display_rate_link = link;
    display_rate_deactivate_obs = [NSNotificationCenter.defaultCenter
        addObserverForName:UISceneWillDeactivateNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    display_rate_link.paused = YES;
                }];
    display_rate_activate_obs = [NSNotificationCenter.defaultCenter
        addObserverForName:UISceneDidActivateNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    display_rate_link.paused = NO;
                }];
    printf("iOS PoC: display refresh hint %d Hz (range %.0f..%.0f preferred %.0f)\n",
           hz, lo, hi, pref);
}

@interface BBLandscapeCover : UIViewController
@end

@implementation BBLandscapeCover
- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    return UIInterfaceOrientationMaskLandscape;
}
- (BOOL)prefersStatusBarHidden {
    return YES;
}
@end

static UIWindow *cover;

static UIWindowScene *active_scene(void) {
    for (UIScene *candidate in UIApplication.sharedApplication.connectedScenes) {
        if ([candidate isKindOfClass:UIWindowScene.class] &&
            candidate.activationState == UISceneActivationStateForegroundActive)
            return (UIWindowScene *)candidate;
    }
    for (UIScene *candidate in UIApplication.sharedApplication.connectedScenes) {
        if ([candidate isKindOfClass:UIWindowScene.class]) return (UIWindowScene *)candidate;
    }
    return nil;
}

static CGRect scene_bounds(UIWindowScene *scene) {
    if (!scene) return CGRectZero;
    UIWindow *window = scene.windows.firstObject;
    if (window && !CGRectIsEmpty(window.bounds)) return window.bounds;
    if (@available(iOS 26.0, *)) {
        CGRect bounds = scene.effectiveGeometry.coordinateSpace.bounds;
        if (!CGRectIsEmpty(bounds)) return bounds;
    }
    return scene.coordinateSpace.bounds;
}

/* True on iPad-class and unfolded iPhone Duo displays (wide short side or near-square ratio). */
int bb_ios_is_large_display(void) {
    UIWindowScene *scene = active_scene();
    CGRect bounds = scene_bounds(scene);
    if (CGRectIsEmpty(bounds)) bounds = UIScreen.mainScreen.bounds;
    const CGFloat short_side = MIN(bounds.size.width, bounds.size.height);
    const CGFloat long_side = MAX(bounds.size.width, bounds.size.height);
    const CGFloat ratio = short_side > 0 ? long_side / short_side : 16.0 / 9.0;
    return short_side >= 600.0 || ratio < 1.65;
}

/* The launcher opens as the phone is held: an app that ended while the game had turned it to
 * landscape came back in landscape (the launcher allows every orientation, so nothing turned it
 * back). When its scene first becomes active, it turns to the device's orientation, portrait
 * unless the phone is held sideways (skip forcing portrait on unfolded Duo / iPad-class displays). */
__attribute__((constructor)) static void follow_device_orientation(void) {
    static id observer;
    observer = [NSNotificationCenter.defaultCenter
        addObserverForName:UISceneDidActivateNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    [NSNotificationCenter.defaultCenter removeObserver:observer];
                    if (![note.object isKindOfClass:UIWindowScene.class]) return;
                    UIWindowScene *scene = (UIWindowScene *)note.object;
                    CGRect bounds = scene_bounds(scene);
                    const CGFloat short_side = MIN(bounds.size.width, bounds.size.height);
                    const CGFloat long_side = MAX(bounds.size.width, bounds.size.height);
                    if (short_side >= 600.0 || (short_side > 0 && long_side / short_side < 1.65)) return;
                    UIDeviceOrientation device = UIDevice.currentDevice.orientation;
                    UIInterfaceOrientationMask mask =
                        device == UIDeviceOrientationLandscapeLeft    ? UIInterfaceOrientationMaskLandscapeRight
                        : device == UIDeviceOrientationLandscapeRight ? UIInterfaceOrientationMaskLandscapeLeft
                                                                      : UIInterfaceOrientationMaskPortrait;
                    [scene
                        requestGeometryUpdateWithPreferences:[[UIWindowSceneGeometryPreferencesIOS alloc]
                                                                 initWithInterfaceOrientations:mask]
                                                errorHandler:nil];
                }];
}

void bb_ios_landscape(void) {
    UIWindowScene *scene = active_scene();
    if (!scene) return;
    const int large = bb_ios_is_large_display();
    /* The launcher steps aside for the game: its web view stops loading and leaves its window, and
     * its windows lose their controllers and are hidden, so WebKit neither draws nor lays out while
     * the game starts (its regions in this process grew 256 -> 512 MiB during the game's start,
     * the room the game ran short of). The app ends with the game, so nothing is put back. */
    Class webViewClass = NSClassFromString(@"WKWebView");
    unsigned torn_down = 0;
    for (UIWindow *window in scene.windows) {
        NSMutableArray<UIView *> *views = [NSMutableArray arrayWithObject:window];
        while (views.count) {
            UIView *view = views.lastObject;
            [views removeLastObject];
            if (webViewClass && [view isKindOfClass:webViewClass]) {
                WKWebView *wv = (WKWebView *)view;
                [wv stopLoading];
                WKUserContentController *ucc = wv.configuration.userContentController;
                if ([ucc respondsToSelector:@selector(removeAllScriptMessageHandlers)]) {
                    [ucc removeAllScriptMessageHandlers];
                }
                [ucc removeAllUserScripts];
                wv.navigationDelegate = nil;
                wv.UIDelegate = nil;
                [wv loadHTMLString:@"" baseURL:nil];
                [wv removeFromSuperview];
                ++torn_down;
                continue;
            }
            [views addObjectsFromArray:view.subviews];
        }
        window.rootViewController = nil;
        window.hidden = YES;
    }
    if (torn_down) printf("iOS PoC: tore down %u WKWebView(s)\n", torn_down);
    if (large) {
        /* Unfolded iPhone Duo / iPad-class display: keep the scene's native full-screen orientation
         * without locking to landscape or waiting on a geometry update the windowing mode may refuse. */
        UIViewController *controller = [UIViewController new];
        controller.view.backgroundColor = UIColor.blackColor;
        cover = [[UIWindow alloc] initWithWindowScene:scene];
        cover.backgroundColor = UIColor.blackColor;
        cover.rootViewController = controller;
        [cover makeKeyAndVisible];
        printf("iOS PoC: large display detected, keeping native orientation\n");
        return;
    }
    BBLandscapeCover *controller = [BBLandscapeCover new];
    controller.view.backgroundColor = UIColor.blackColor;
    cover = [[UIWindow alloc] initWithWindowScene:scene];
    cover.backgroundColor = UIColor.blackColor;
    cover.rootViewController = controller;
    [cover makeKeyAndVisible];
    [controller setNeedsUpdateOfSupportedInterfaceOrientations];
    __block BOOL refused = NO;
    if (!UIInterfaceOrientationIsLandscape(scene.effectiveGeometry.interfaceOrientation)) {
        UIWindowSceneGeometryPreferencesIOS *landscape =
            [[UIWindowSceneGeometryPreferencesIOS alloc] initWithInterfaceOrientations:UIInterfaceOrientationMaskLandscape];
        [scene requestGeometryUpdateWithPreferences:landscape
                                       errorHandler:^(NSError *error) {
                                           refused = YES;
                                           NSLog(@"Landscape: the rotation was refused: %@", error);
                                       }];
    }
    /* The rotation finishes on the main run loop: at most a second, unless refused. */
    for (int i = 0; i < 100 && !refused && !UIInterfaceOrientationIsLandscape(scene.effectiveGeometry.interfaceOrientation); ++i)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    printf("iOS PoC: landscape %s\n", UIInterfaceOrientationIsLandscape(scene.effectiveGeometry.interfaceOrientation) ? "set" : (refused ? "refused" : "not set"));
}

/* The screen's size in pixels, landscape (wider than tall): the game's output takes its shape.
 * Reads the active UIWindowScene geometry and nativeScale so foldable displays (iPhone Duo) report
 * their active inner/outer panel accurately, falling back to UIScreen.mainScreen.nativeBounds. */
void bb_ios_screen_pixels(int *width, int *height) {
    UIWindowScene *scene = active_scene();
    CGRect bounds = scene_bounds(scene);
    CGFloat scale = scene && scene.screen ? scene.screen.nativeScale : 0.0;
    int a = 0, b = 0;
    const char *source = "mainScreen";
    if (!CGRectIsEmpty(bounds) && scale > 0.0) {
        a = (int)llround(bounds.size.width * scale);
        b = (int)llround(bounds.size.height * scale);
        source = "windowScene";
    } else {
        const CGRect native = UIScreen.mainScreen.nativeBounds;
        a = (int)llround(native.size.width);
        b = (int)llround(native.size.height);
        scale = UIScreen.mainScreen.nativeScale;
    }
    *width = a > b ? a : b;
    *height = a > b ? b : a;
    printf("iOS PoC: screen pixels %dx%d (source %s, bounds %.1fx%.1f, scale %.2f, aspect %.3f)\n",
           *width, *height, source, bounds.size.width, bounds.size.height, scale,
           *height > 0 ? (double)*width / *height : 0.0);
}
