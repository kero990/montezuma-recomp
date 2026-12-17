#!/usr/bin/env python3
"""Patch the SDL2 2.30.x source tree for the iOS 13+ UIScene lifecycle.

Starting with apps linked against the iOS 26 SDK, UIKit requires the UIScene
lifecycle (Apple TN3187: "UIScene lifecycle will soon be required"); an app
that still only has a UIApplicationDelegate and a UIApplicationSceneManifest-
less Info.plist is terminated at launch.  SDL2 2.30.11 predates UIScene
support: it passes a plain UIApplicationDelegate to UIApplicationMain() and
creates its UIWindow with -initWithFrame:, which never appears when a scene
is active.

This script (idempotent, checked with markers) adds:

  * SDLUIKitSceneDelegate (UIApplicationDelegate + UIWindowSceneDelegate),
    which creates the launch window with -initWithWindowScene:, calls
    SDL_main from -scene:willConnectToSession:options: and answers
    -application:configurationForConnectingSceneSession:options:.
  * SDL_UIKitGetWindowScene(): the connected UIWindowScene (or nil).
  * UIKit_CreateWindow(): -initWithWindowScene: when a scene exists.
  * UIKit_ShowMessageBoxAlertController(): alert window attached to the scene
    and presented after it is actually on screen.

SDL_UIKitRunApp() selects the scene delegate only when Info.plist contains
UIApplicationSceneManifest, so apps that do not adopt scenes keep working as
before.  The app's Info.plist (platform/ios/Info.plist.in) sets
UISceneDelegateClassName = SDLUIKitSceneDelegate and UIApplicationMain runs
with the same class as the app delegate.

Usage: patch_sdl2_ios.py <path to SDL2 source tree>
"""
import pathlib
import sys


def patch(path, old, new, marker):
    p = pathlib.Path(path)
    text = p.read_text()
    if marker in text:
        return False
    if old not in text:
        raise SystemExit("patch_sdl2_ios: anchor not found in %s" % path)
    p.write_text(text.replace(old, new, 1))
    return True


HEADER_OLD = """@property (nonatomic) UIWindow *window;

@end

/* vi: set ts=4 sw=4 expandtab: */
"""

HEADER_NEW = """@property (nonatomic) UIWindow *window;

@end

#if !TARGET_OS_TV && __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000
/* iOS 13+ UIScene lifecycle (required for apps linked against the iOS 26 SDK).
 * SDLUIKitSceneDelegate runs SDL_main once the window scene is connected. */
API_AVAILABLE(ios(13.0))
@interface SDLUIKitSceneDelegate : NSObject <UIApplicationDelegate, UIWindowSceneDelegate>

+ (NSString *)getSceneDelegateClassName;

@end

/* The window scene connected to SDLUIKitSceneDelegate, or nil (iOS < 13). */
UIWindowScene *SDL_UIKitGetWindowScene(void) API_AVAILABLE(ios(13.0));
#endif

/* vi: set ts=4 sw=4 expandtab: */
"""

APPDELEGATE_RUNAPP_OLD = """    /* Give over control to run loop, SDLUIKitDelegate will handle most things from here */
    @autoreleasepool {
        UIApplicationMain(argc, argv, nil, [SDLUIKitDelegate getAppDelegateClassName]);
    }
"""

APPDELEGATE_RUNAPP_NEW = """    /* Give over control to run loop, SDLUIKitDelegate will handle most things from here */
    @autoreleasepool {
        NSString *delegateName = [SDLUIKitDelegate getAppDelegateClassName];
#if !TARGET_OS_TV && __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000
        /* Apps that declare UIApplicationSceneManifest in Info.plist use the
         * iOS 13+ scene lifecycle (SDLUIKitSceneDelegate); older apps keep the
         * plain UIApplicationDelegate lifecycle. */
        if (@available(iOS 13.0, tvOS 13.0, *)) {
            if ([[NSBundle mainBundle] objectForInfoDictionaryKey:@"UIApplicationSceneManifest"] != nil) {
                delegateName = [SDLUIKitSceneDelegate getSceneDelegateClassName];
            }
        }
#endif
        UIApplicationMain(argc, argv, nil, delegateName);
    }
"""

SCENE_IMPL = """#if !TARGET_OS_TV && __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000
/* ---- iOS 13+ UIScene lifecycle ----------------------------------------- */

static BOOL SDL_main_started;
static UIWindowScene *SDL_activeWindowScene;

UIWindowScene *SDL_UIKitGetWindowScene(void)
{
    if (@available(iOS 13.0, *)) {
        if (SDL_activeWindowScene != nil) {
            /* The scene might have been disconnected; make sure it is still
             * one of the connected scenes before handing it out. */
            for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
                if (scene == SDL_activeWindowScene) {
                    return SDL_activeWindowScene;
                }
            }
        }
        for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
            if ([scene isKindOfClass:[UIWindowScene class]]) {
                return (UIWindowScene *)scene;
            }
        }
    }
    return nil;
}

@implementation SDLUIKitSceneDelegate
{
    UIWindow *launchWindow;
    NSMutableArray *launchURLs;
}

+ (NSString *)getSceneDelegateClassName
{
    return @"SDLUIKitSceneDelegate";
}

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)connectionOptions
{
    NSBundle *bundle;
    UIWindowScene *windowScene;

    if (![scene isKindOfClass:[UIWindowScene class]]) {
        return;
    }
    windowScene = (UIWindowScene *)scene;

    if (SDL_main_started) {
        /* A second scene (e.g. an external display): forward URLs only. */
        for (UIOpenURLContext *urlContext in connectionOptions.URLContexts) {
            [self handleURL:urlContext.URL];
        }
        return;
    }

    windowScene.delegate = self;
    SDL_activeWindowScene = windowScene;

    bundle = [NSBundle mainBundle];

#ifdef SDL_IPHONE_LAUNCHSCREEN
    {
        UIViewController *vc = nil;
        NSString *screenname = [bundle objectForInfoDictionaryKey:@"UILaunchStoryboardName"];

        if (screenname) {
            @try {
                UIStoryboard *storyboard = [UIStoryboard storyboardWithName:screenname bundle:bundle];
                __auto_type storyboardVc = [storyboard instantiateInitialViewController];
                vc = [[SDLLaunchStoryboardViewController alloc] initWithStoryboardViewController:storyboardVc];
            }
            @catch (NSException *exception) {
                /* Do nothing (there's more code to execute below). */
            }
        }

        if (vc == nil) {
            vc = [[SDLLaunchScreenController alloc] initWithNibName:screenname bundle:bundle];
        }

        if (vc.view) {
            launchWindow = [[UIWindow alloc] initWithWindowScene:windowScene];
            launchWindow.frame = windowScene.coordinateSpace.bounds;
            launchWindow.windowLevel = UIWindowLevelNormal + 1.0;
            launchWindow.hidden = NO;
            launchWindow.rootViewController = vc;
        }
    }
#endif

    /* Set working directory to resource path */
    [[NSFileManager defaultManager] changeCurrentDirectoryPath:[bundle resourcePath]];

    /* register a callback for the idletimer hint */
    SDL_AddHintCallback(SDL_HINT_IDLE_TIMER_DISABLED,
                        SDL_IdleTimerDisabledChanged, NULL);

    launchURLs = [[NSMutableArray alloc] init];
    for (UIOpenURLContext *urlContext in connectionOptions.URLContexts) {
        [launchURLs addObject:urlContext.URL];
    }

    SDL_SetMainReady();
    SDL_main_started = YES;
    [self performSelector:@selector(postFinishLaunch) withObject:nil afterDelay:0.0];
}

- (void)hideLaunchScreen
{
    UIWindow *window = launchWindow;

    if (!window || window.hidden) {
        return;
    }

    launchWindow = nil;

    /* Do a nice animated fade-out (roughly matches the real launch behavior.) */
    [UIView animateWithDuration:0.2 animations:^{
        window.alpha = 0.0;
    } completion:^(BOOL finished) {
        window.hidden = YES;
        UIKit_ForceUpdateHomeIndicator(); /* Wait for launch screen to hide so settings are applied to the actual view controller. */
    }];
}

- (void)postFinishLaunch
{
    /* Hide the launch screen the next time the run loop is run. */
    [self performSelector:@selector(hideLaunchScreen) withObject:nil afterDelay:0.0];
    [self performSelector:@selector(processLaunchURLs) withObject:nil afterDelay:0.0];

    /* run the user's application, passing argc and argv */
    SDL_iPhoneSetEventPump(SDL_TRUE);
    exit_status = forward_main(forward_argc, forward_argv);
    SDL_iPhoneSetEventPump(SDL_FALSE);

    if (launchWindow) {
        launchWindow.hidden = YES;
        launchWindow = nil;
    }
}

- (void)processLaunchURLs
{
    for (NSURL *url in launchURLs) {
        [self handleURL:url];
    }
    launchURLs = nil;
}

- (void)handleURL:(NSURL *)url
{
    NSURL *fileURL = url.filePathURL;
    if (fileURL != nil) {
        SDL_SendDropFile(NULL, fileURL.path.UTF8String);
    } else {
        SDL_SendDropFile(NULL, url.absoluteString.UTF8String);
    }
    SDL_SendDropComplete(NULL);
}

- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts
{
    for (UIOpenURLContext *context in URLContexts) {
        [self handleURL:context.URL];
    }
}

- (void)scene:(UIScene *)scene continueUserActivity:(NSUserActivity *)userActivity
{
    if (userActivity.webpageURL) {
        [self handleURL:userActivity.webpageURL];
    }
}

- (UISceneConfiguration *)application:(UIApplication *)application configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession options:(UISceneConnectionOptions *)options
{
    /* Signals that the app supports the UIScene life cycle; UIKit may also
     * take the scene delegate class from UIApplicationSceneManifest. */
    UISceneConfiguration *config = [[UISceneConfiguration alloc] initWithName:@"SDLSceneConfiguration" sessionRole:connectingSceneSession.role];
    config.delegateClass = [SDLUIKitSceneDelegate class];
    return config;
}

@end
#endif /* !TARGET_OS_TV && __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000 */

"""

APPDELEGATE_IMPL_OLD = """@implementation SDLUIKitDelegate {
    UIWindow *launchWindow;
}
"""

WINDOW_OLD = """        /* ignore the size user requested, and make a fullscreen window */
        /* !!! FIXME: can we have a smaller view? */
        uiwindow = [[SDL_uikitwindow alloc] initWithFrame:data.uiscreen.bounds];
"""

WINDOW_NEW = """        /* ignore the size user requested, and make a fullscreen window */
        /* !!! FIXME: can we have a smaller view? */
        uiwindow = nil;
#if !TARGET_OS_TV && __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000
        /* Under the UIScene lifecycle a UIWindow must be created for its
         * UIWindowScene (-initWithWindowScene:), otherwise it never shows. */
        if (@available(iOS 13.0, *)) {
            UIWindowScene *windowScene = SDL_UIKitGetWindowScene();
            if (windowScene != nil) {
                uiwindow = [[SDL_uikitwindow alloc] initWithWindowScene:windowScene];
            }
        }
#endif
        if (uiwindow == nil) {
            uiwindow = [[SDL_uikitwindow alloc] initWithFrame:data.uiscreen.bounds];
        }
"""

MSGBOX_IMPORT_OLD = """#include "SDL.h"
#include "SDL_uikitvideo.h"
#include "SDL_uikitwindow.h"
"""

MSGBOX_IMPORT_NEW = """#include "SDL.h"
#include "SDL_uikitvideo.h"
#include "SDL_uikitwindow.h"
#import "SDL_uikitappdelegate.h"
"""

MSGBOX_WINDOW_OLD = """    if (window == nil || window.rootViewController == nil) {
        alertwindow = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
        alertwindow.rootViewController = [UIViewController new];
        alertwindow.windowLevel = UIWindowLevelAlert;

        window = alertwindow;

        [alertwindow makeKeyAndVisible];
    }
"""

MSGBOX_WINDOW_NEW = """    if (window == nil || window.rootViewController == nil) {
        alertwindow = nil;
#if !TARGET_OS_TV && __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000
        /* Attach the alert window to the app's UIWindowScene: a window made
         * with -initWithFrame: alone does not appear in a scene-based app. */
        if (@available(iOS 13.0, *)) {
            UIWindowScene *windowScene = SDL_UIKitGetWindowScene();
            if (windowScene != nil) {
                alertwindow = [[UIWindow alloc] initWithWindowScene:windowScene];
            }
        }
#endif
        if (alertwindow == nil) {
            alertwindow = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
        }
        alertwindow.rootViewController = [UIViewController new];
        alertwindow.windowLevel = UIWindowLevelAlert;

        window = alertwindow;

        [alertwindow makeKeyAndVisible];

        /* Let UIKit put the window on screen before presenting the alert;
         * presenting in the same run loop turn otherwise fails with
         * "view is not in the window hierarchy". */
        {
            NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:1.0];
            while (window.rootViewController.view.window == nil &&
                   [deadline timeIntervalSinceNow] > 0) {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
            }
        }
    }
"""


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: patch_sdl2_ios.py <SDL2 source dir>")
    root = pathlib.Path(sys.argv[1])
    uikit = root / "src" / "video" / "uikit"
    if not (uikit / "SDL_uikitappdelegate.m").is_file():
        raise SystemExit("not an SDL2 source tree: %s" % root)

    changed = 0
    changed += patch(uikit / "SDL_uikitappdelegate.h",
                     HEADER_OLD, HEADER_NEW,
                     "SDLUIKitSceneDelegate")
    changed += patch(uikit / "SDL_uikitappdelegate.m",
                     APPDELEGATE_RUNAPP_OLD, APPDELEGATE_RUNAPP_NEW,
                     "delegateName = [SDLUIKitSceneDelegate")
    changed += patch(uikit / "SDL_uikitappdelegate.m",
                     APPDELEGATE_IMPL_OLD, SCENE_IMPL + APPDELEGATE_IMPL_OLD,
                     "SDL_main_started")
    changed += patch(uikit / "SDL_uikitwindow.m",
                     WINDOW_OLD, WINDOW_NEW,
                     "SDL_UIKitGetWindowScene")
    changed += patch(uikit / "SDL_uikitmessagebox.m",
                     MSGBOX_IMPORT_OLD, MSGBOX_IMPORT_NEW,
                     '#import "SDL_uikitappdelegate.h"')
    changed += patch(uikit / "SDL_uikitmessagebox.m",
                     MSGBOX_WINDOW_OLD, MSGBOX_WINDOW_NEW,
                     "SDL_UIKitGetWindowScene")
    print("patch_sdl2_ios: %d change(s) in %s" %
          (changed, root))


if __name__ == "__main__":
    main()
