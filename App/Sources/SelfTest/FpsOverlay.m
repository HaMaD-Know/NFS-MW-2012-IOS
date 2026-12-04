// Shell 0.1.39: the fps counter at the top of the screen while the game runs.
// The host library (RexHeadlessHost.cpp) calls nfsmw_overlay_set_text twice a second from the
// Play loop, which runs on the main thread; the label sits on top of the game's window.
#import <UIKit/UIKit.h>

#include "SelfTest.h"

static UILabel *g_fps_label = nil;

static UIWindow *FpsOverlayWindow(void) {
  UIWindow *best = nil;
  for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
    if (![scene isKindOfClass:[UIWindowScene class]]) continue;
    for (UIWindow *window in ((UIWindowScene *)scene).windows) {
      if (window.hidden) continue;
      if (window.isKeyWindow) return window;
      best = window;  // the last visible window is the newest (the game's)
    }
  }
  return best;
}

static void FpsOverlaySet(NSString *text) {
  UIWindow *window = FpsOverlayWindow();
  if (!window) return;
  if (!g_fps_label) {
    g_fps_label = [[UILabel alloc] initWithFrame:CGRectZero];
    g_fps_label.font = [UIFont monospacedDigitSystemFontOfSize:20 weight:UIFontWeightBold];
    g_fps_label.textColor = UIColor.yellowColor;
    g_fps_label.backgroundColor = [UIColor colorWithWhite:0 alpha:0.5];
    g_fps_label.textAlignment = NSTextAlignmentCenter;
    g_fps_label.layer.cornerRadius = 8;
    g_fps_label.layer.masksToBounds = YES;
    g_fps_label.layer.zPosition = 10000;
    g_fps_label.userInteractionEnabled = NO;
  }
  if (g_fps_label.superview != window) {
    [g_fps_label removeFromSuperview];
    [window addSubview:g_fps_label];
  }
  g_fps_label.text = text;
  const CGFloat width = 110, height = 32;
  const CGFloat top = window.safeAreaInsets.top + 8;
  g_fps_label.frame = CGRectMake((window.bounds.size.width - width) / 2, top, width, height);
  [window bringSubviewToFront:g_fps_label];
}

void nfsmw_overlay_set_text(const char *text) {
  if (!text) return;
  NSString *string = [NSString stringWithUTF8String:text];
  if (!string) return;
  if (NSThread.isMainThread) {
    FpsOverlaySet(string);
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      FpsOverlaySet(string);
    });
  }
}
