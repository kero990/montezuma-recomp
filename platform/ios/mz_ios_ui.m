/*
 * mz_ios_ui.m - native UIKit helpers for the iOS build.
 *
 *  - mz_ios_log_init(): redirect stderr to Documents/montezuma.log so the
 *    launcher diagnostics are readable on a device without Xcode.
 *  - mz_ios_show_import_guide(): in-app screen with the steps for copying the
 *    original game files into the app's Documents folder (visible in the
 *    Files app / Finder file sharing) and a "re-check" button.  The app
 *    bundle ships no game data (see src/mz_platform.c).
 *
 * The app adopts the UIScene lifecycle (see platform/ios/Info.plist.in and
 * tools/patch_sdl2_ios.py), so windows must be created with
 * -[UIWindow initWithWindowScene:] and shown on the connected scene.
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* stderr -> Documents/montezuma.log                                         */
/* ------------------------------------------------------------------------- */
void mz_ios_log_init(void)
{
    @autoreleasepool {
        NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Documents"];
        NSString *path = [dir stringByAppendingPathComponent:@"montezuma.log"];

        [[NSFileManager defaultManager] createDirectoryAtPath:dir
                                  withIntermediateDirectories:YES
                                                   attributes:nil
                                                        error:nil];
        if (freopen([path fileSystemRepresentation], "w", stderr) == NULL) {
            path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"montezuma.log"];
            freopen([path fileSystemRepresentation], "w", stderr);
        }
        setvbuf(stderr, NULL, _IOLBF, 0);
        fprintf(stderr, "[ios] log: %s\n", [path UTF8String]);
        fflush(stderr);
    }
}

/* ------------------------------------------------------------------------- */
/* Import guide                                                              */
/* ------------------------------------------------------------------------- */
static BOOL mz_guide_done;
static int mz_guide_retry;
static NSString *mz_ios_guide_reason;

@interface MZImportGuideController : UIViewController
@end

@implementation MZImportGuideController

- (UIButton *)buttonWithTitle:(NSString *)title
                       action:(SEL)action
                      primary:(BOOL)primary
{
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont boldSystemFontOfSize:17.0];
    b.titleLabel.adjustsFontSizeToFitWidth = YES;
    b.titleLabel.minimumScaleFactor = 0.7;
    b.layer.cornerRadius = 10.0;
    b.contentEdgeInsets = UIEdgeInsetsMake(10.0, 14.0, 10.0, 14.0);
    if (primary) {
        b.backgroundColor = [UIColor colorWithRed:0.84f green:0.25f blue:0.20f alpha:1.0f];
    } else {
        b.backgroundColor = [UIColor colorWithWhite:0.22f alpha:1.0f];
    }
    [b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return b;
}

- (void)viewDidLoad
{
    [super viewDidLoad];

    self.view.backgroundColor = [UIColor colorWithRed:0.07f green:0.08f blue:0.11f alpha:1.0f];

    UILabel *title = [[UILabel alloc] init];
    title.text = @"需要导入游戏文件";
    title.textColor = [UIColor whiteColor];
    title.font = [UIFont boldSystemFontOfSize:26.0];
    title.textAlignment = NSTextAlignmentCenter;
    title.translatesAutoresizingMaskIntoConstraints = NO;

    UITextView *body = [[UITextView alloc] init];
    body.editable = NO;
    body.selectable = NO;
    body.scrollEnabled = YES;
    body.backgroundColor = [UIColor clearColor];
    body.textColor = [UIColor colorWithWhite:0.93f alpha:1.0f];
    body.font = [UIFont systemFontOfSize:16.0];
    body.textContainerInset = UIEdgeInsetsMake(0.0, 0.0, 0.0, 0.0);
    NSString *detail = @"";
    if (mz_ios_guide_reason != nil && mz_ios_guide_reason.length > 0) {
        detail = [NSString stringWithFormat:@"\n\n⚠️ 当前检测到的问题：%@\n", mz_ios_guide_reason];
    }
    body.text = [NSString stringWithFormat:@"%@%@",
        detail,
        @"本应用不包含游戏本体，需要你把原版游戏文件拷贝到本应用的文件夹中。\n\n"
         "方法一：在 iPhone / iPad 上操作\n"
         "1. 打开“文件” App，点“浏览”。\n"
         "2. 在“我的 iPhone”（或“我的 iPad”）里找到“Montezuma”文件夹并进入。\n"
         "3. 把原版游戏目录里的 TheTreasuresofMontezuma.exe、Data 文件夹、Music 文件夹"
         "和 bass.dll 全部拷贝进去。\n"
         "   （直接放在 Montezuma 文件夹里，或新建一个子文件夹把这四项一起放进去都可以。）\n\n"
         "方法二：用电脑拷贝\n"
         "• macOS：用数据线连接设备，在“访达”侧边栏选择设备 →“文件”→ Montezuma，"
         "把游戏文件拖进去。\n"
         "• Windows：打开 iTunes → 设备 →“文件共享”→ Montezuma，把游戏文件复制进去。\n\n"
         "拷贝完成后回到这里，点“重新检查”即可开始游戏。"];
    body.translatesAutoresizingMaskIntoConstraints = NO;

    UIButton *filesBtn = [self buttonWithTitle:@"打开“文件”App"
                                       action:@selector(filesTapped)
                                      primary:NO];
    UIButton *retryBtn = [self buttonWithTitle:@"重新检查"
                                       action:@selector(retryTapped)
                                      primary:YES];
    UIButton *quitBtn = [self buttonWithTitle:@"退出"
                                       action:@selector(quitTapped)
                                      primary:NO];

    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:@[filesBtn, retryBtn, quitBtn]];
    buttons.axis = UILayoutConstraintAxisHorizontal;
    buttons.spacing = 12.0;
    buttons.distribution = UIStackViewDistributionFillEqually;
    buttons.translatesAutoresizingMaskIntoConstraints = NO;

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[title, body, buttons]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 14.0;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12.0],
        [stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-12.0],
        [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:28.0],
        [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-28.0],
        [title.heightAnchor constraintGreaterThanOrEqualToConstant:32.0],
        [buttons.heightAnchor constraintEqualToConstant:46.0],
    ]];
}

- (UIInterfaceOrientationMask)supportedInterfaceOrientations
{
    return UIInterfaceOrientationMaskLandscape;
}

- (BOOL)prefersStatusBarHidden
{
    return YES;
}

- (void)filesTapped
{
    /* Opens the Files app; harmless if the system ignores the scheme. */
    NSURL *url = [NSURL URLWithString:@"shareddocuments://"];
    if (url != nil) {
        [[UIApplication sharedApplication] openURL:url options:@{} completionHandler:nil];
    }
}

- (void)retryTapped
{
    mz_guide_retry = 1;
    mz_guide_done = YES;
}

- (void)quitTapped
{
    mz_guide_retry = 0;
    mz_guide_done = YES;
    exit(0);
}

@end

static void mz_ios_show_import_guide_main(void)
{
    UIWindowScene *scene = nil;
    UIWindow *window;
    MZImportGuideController *vc;

    if (@available(iOS 13.0, *)) {
        for (UIScene *s in [UIApplication sharedApplication].connectedScenes) {
            if ([s isKindOfClass:[UIWindowScene class]]) {
                scene = (UIWindowScene *)s;
                break;
            }
        }
    }

    if (scene == nil) {
        /* The scene may still be connecting when SDL_main is forwarded;
         * give UIKit a moment before falling back to a frameless window. */
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while (scene == nil && [deadline timeIntervalSinceNow] > 0) {
            @autoreleasepool {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
            }
            if (@available(iOS 13.0, *)) {
                for (UIScene *s in [UIApplication sharedApplication].connectedScenes) {
                    if ([s isKindOfClass:[UIWindowScene class]]) {
                        scene = (UIWindowScene *)s;
                        break;
                    }
                }
            }
        }
    }
    fprintf(stderr, "[stage] import guide window scene=%s\n", scene != nil ? "yes" : "no");

    mz_guide_done = NO;
    mz_guide_retry = 0;

    @try {
        if (scene != nil) {
            window = [[UIWindow alloc] initWithWindowScene:scene];
        } else {
            /* Without a connected scene -initWithFrame: alone is not a valid
             * key window on iOS 13+; never let an exception take down the
             * process before the user sees the import instructions. */
            window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
        }
        vc = [[MZImportGuideController alloc] init];
        window.rootViewController = vc;
        window.windowLevel = UIWindowLevelAlert + 1.0;
        window.backgroundColor = [UIColor blackColor];
        [window makeKeyAndVisible];
        fprintf(stderr, "[stage] import guide visible\n");

        while (!mz_guide_done) {
            @autoreleasepool {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate distantFuture]];
            }
        }
        window.hidden = YES;
        fprintf(stderr, "[stage] import guide closed (retry=%d)\n", mz_guide_retry);
    }
    @catch (NSException *e) {
        fprintf(stderr, "[stage] import guide UIKit exception: %s | %s\n",
                [[e name] UTF8String], [[e reason] UTF8String]);
        fflush(stderr);
        mz_guide_done = YES;
        mz_guide_retry = 0;
    }
}

int mz_ios_show_import_guide(const char *documents_path, const char *reason)
{
    (void)documents_path;
    mz_ios_guide_reason = reason && *reason ? [[NSString alloc] initWithUTF8String:reason] : @"";
    fprintf(stderr, "[stage] import guide requested: %s\n", reason ? reason : "(no reason)");
    if ([NSThread isMainThread]) {
        mz_ios_show_import_guide_main();
    } else {
        dispatch_sync(dispatch_get_main_queue(), ^{
            mz_ios_show_import_guide_main();
        });
    }
    return mz_guide_retry;
}
