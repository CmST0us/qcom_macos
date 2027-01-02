// SPDX-License-Identifier: MIT
// One Aqua LaunchAgent invocation: QcomMacosMotion --ram-motion
// Submit a single moving layer for WindowServer to composite. CA positions
// are estimates. Correlate the interval with DPU latches and output pixels.
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <math.h>
#include <os/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "qcom_macos_login_trial.h"
#include "qcom_macos_motion_report.h"

enum {
    Width = 1920, Height = 1080, Seconds = QCOM_MACOS_MOTION_SECONDS, RequestedFPS = 60,
    // Use a fixed boot-time window. A longer trial leaves more time for
    // login services without changing the animation or the scoring window.
    LeadSeconds = 100, SettleSeconds = 60,
    Pitch = 4, Rows = 135, Bits = 11, Samples = QCOM_MACOS_MOTION_SAMPLES,
    Travel = Seconds * RequestedFPS * Pitch,
    Columns = (Width + Travel) / Pitch,
};
_Static_assert(Columns <= (1 << Bits) && Height % Rows == 0, "motion chart layout");
_Static_assert(Travel == QCOM_MACOS_MOTION_TRAVEL, "motion report travel");

static uint64_t uptimeUs(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_USEC;
}

static uint64_t cpuUs(void)
{
    return clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) / NSEC_PER_USEC;
}

static void event(const char *name, int status, NSInteger window, int lastPixels)
{
    char line[224];
    snprintf(line, sizeof(line), "event=%s pid=%d up_us=%llu cpu_us=%llu "
             "win=%ld last_ca_px=%d status=%d", name, getpid(), uptimeUs(), cpuUs(),
             (long)window, lastPixels, status);
    printf("QcomMacosMotion %s\n", line);
    fflush(stdout);
    os_log(OS_LOG_DEFAULT, "QcomMacosMotion %{public}s", line);
}

static unsigned trialSeconds(int argc, const char *argv[])
{
    if (argc != 2 || strcmp(argv[1], "--ram-motion") ||
        getuid() != QCOM_MACOS_MOTION_UID || geteuid() != QCOM_MACOS_MOTION_UID)
        return 0;
    enum qcom_macos_login_volume volume;
    unsigned seconds = qcom_macos_login_trial_options(&volume);
    if (!seconds || volume != QCOM_MACOS_LAB_RAM) return 0;

    char args[2048];
    size_t length = sizeof(args);
    if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) || !length ||
        length > sizeof(args) || strnlen(args, length) != length - 1)
        return 0;
    return qcom_macos_motion_trial(args, seconds) ? seconds : 0;
}

static bool publish(struct qcom_macos_motion_report *report)
{
    uuid_string_t boot;
    size_t length = sizeof boot;
    report->pid = (uint32_t)getpid();
    if (sysctlbyname("kern.bootsessionuuid", boot, &length, NULL, 0) ||
        length != sizeof boot || boot[36] || uuid_parse(boot, report->boot_uuid) ||
        !qcom_macos_motion_report_valid(report, qcom_macos_login_trial_seconds(), uptimeUs()))
        return false;

    const char temporary[] = QCOM_MACOS_MOTION_PATH ".tmp";
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW_ANY | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    struct stat st;
    bool complete = !fchmod(fd, 0600) && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                    st.st_uid == QCOM_MACOS_MOTION_UID && st.st_nlink == 1 && (st.st_mode & 07777) == 0600 &&
                    write(fd, report, sizeof *report) == sizeof *report;
    if (!close(fd) && complete && !renamex_np(temporary, QCOM_MACOS_MOTION_PATH, RENAME_EXCL | RENAME_NOFOLLOW_ANY))
        return true;
    unlink(temporary);
    return false;
}

static bool consoleUser(void)
{
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    return [session[(__bridge NSString *)kCGSessionUserIDKey] isEqual:@(getuid())] &&
           [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] &&
           [session[(__bridge NSString *)kCGSessionLoginDoneKey] boolValue];
}

// Each texel spans 4 x 8 output pixels. Read the left edge from either end
// inward, least significant bit first, to recover the absolute column.
// At 60 FPS one step advances one column, with no wrap in 26 s.
static CGImageRef createChart(void)
{
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!space) return NULL;
    CGContextRef bitmap = CGBitmapContextCreate(NULL, Columns, Rows, 8, Columns * 4, space,
                                               kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
    CGColorSpaceRelease(space);
    if (!bitmap) return NULL;
    uint32_t *pixels = CGBitmapContextGetData(bitmap);
    for (int y = 0; y < Rows; ++y) {
        int edge = MIN(y, Rows - 1 - y);
        for (int x = 0; x < Columns; ++x) {
            uint32_t color;
            if (edge < Bits) {
                color = (x & (1 << edge)) ? 0xfff4f8ff : 0xff101c31;
            } else {
                // A sweeping cyan chevron and a gold tick every second.
                int phase = (x + 2 * edge) % RequestedFPS;
                color = 0xff123044 + phase * 0x00020303;
                if (x % RequestedFPS == 0) color = 0xffffb632;
            }
            pixels[y * Columns + x] = color;
        }
    }
    CGImageRef image = CGBitmapContextCreateImage(bitmap);
    CGContextRelease(bitmap);
    return image;
}

static bool fullHD(NSWindow *window, NSScreen *screen)
{
    NSView *view = window.contentView;
    NSSize size = [view convertRectToBacking:view.bounds].size;
    return screen && NSEqualRects(window.frame, screen.frame) &&
           size.width == Width && size.height == Height;
}

@interface QcomMacosMotion : NSObject <CAAnimationDelegate>
@end

@implementation QcomMacosMotion {
    NSWindow *_window;
    CALayer *_strip;
    uint64_t _timeoutUs;
    uint64_t _beginCpuUs;
    uint64_t _desktopSince;
    uint64_t _visibleSince;
    struct qcom_macos_motion_report _report;
    int _lastPixels;
    unsigned _samples;
}

- (void)finish:(int)status reason:(const char *)reason
{
    event(reason, status, _window.windowNumber, _lastPixels);
    exit(status);
}

- (void)showChart
{
    NSScreen *screen = NSScreen.screens.firstObject;
    if (!screen) return [self finish:4 reason:"screen"];
    _window = [[NSWindow alloc] initWithContentRect:screen.frame styleMask:NSWindowStyleMaskBorderless
                                           backing:NSBackingStoreBuffered defer:NO];
    _window.level = NSStatusWindowLevel;
    _window.hasShadow = NO;
    _window.opaque = YES;
    _window.ignoresMouseEvents = YES;
    _window.animationBehavior = NSWindowAnimationBehaviorNone;
    NSView *view = [[NSView alloc] initWithFrame:_window.contentView.bounds];
    CALayer *root = [CALayer layer];
    root.frame = view.bounds;
    root.masksToBounds = YES;
    view.layer = root;
    view.wantsLayer = YES;
    _window.contentView = view;
    if (!fullHD(_window, screen)) return [self finish:4 reason:"geometry"];

    CGImageRef chart = createChart();
    if (!chart) return [self finish:5 reason:"chart"];
    CGFloat distance = Travel / _window.backingScaleFactor;
    _strip = [CALayer layer];
    _strip.anchorPoint = CGPointZero;
    _strip.bounds = CGRectMake(0, 0, NSWidth(view.bounds) + distance, NSHeight(view.bounds));
    _strip.contents = (__bridge id)chart;
    CGImageRelease(chart);
    _strip.contentsGravity = kCAGravityResize;
    _strip.magnificationFilter = kCAFilterNearest;
    _strip.opaque = YES;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [root addSublayer:_strip];
    [_window orderFrontRegardless];
    [CATransaction commit];
    [CATransaction flush];
}

- (void)start
{
    _timeoutUs = uptimeUs() + (Seconds + 4) * USEC_PER_SEC;
    alarm(Seconds + 6);
    CGFloat distance = Travel / _window.backingScaleFactor;
    CABasicAnimation *slide = [CABasicAnimation animationWithKeyPath:@"position.x"];
    slide.fromValue = @0;
    slide.toValue = @(-distance);
    slide.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear];
    slide.duration = Seconds;
    slide.preferredFrameRateRange = CAFrameRateRangeMake(RequestedFPS, RequestedFPS, RequestedFPS);
    slide.delegate = self;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _strip.position = CGPointMake(-distance, 0);
    [_strip addAnimation:slide forKey:@"motion"];
    [CATransaction commit];
    [CATransaction flush];
}

- (void)animationDidStart:(CAAnimation *)animation
{
    _report.begin_us = uptimeUs();
    _beginCpuUs = cpuUs();
    event("begin", 0, _window.windowNumber, 0);
}

- (void)animationDidStop:(CAAnimation *)animation finished:(BOOL)finished
{
    _report.end_us = uptimeUs();
    _report.cpu_us = cpuUs() - _beginCpuUs;
    if (!finished || _samples != Samples || _report.end_us >= _timeoutUs ||
        _report.end_us - _report.begin_us < (Seconds - 1) * USEC_PER_SEC)
        return [self finish:7 reason:"incomplete"];
    if (!publish(&_report)) return [self finish:10 reason:"report"];
    [self finish:0 reason:"end"];
}

// A single transaction drives the animation. The one-second observer
// samples position and visibility without waking a client on every frame.
- (void)poll:(NSTimer *)timer
{
    uint64_t at = uptimeUs();
    uint64_t showAfter = [timer.userInfo unsignedLongLongValue];
    if (!_timeoutUs && at >= showAfter + (LeadSeconds - Seconds - 35) * USEC_PER_SEC)
        return [self finish:3 reason:"desktop"];
    if (!_window) {
        // Keep the first login's app launches outside the steady desktop
        // workload. Stay off-screen while Finder and Dock settle.
        if (!consoleUser() ||
            ![NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.finder"].count ||
            ![NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.dock"].count) {
            _desktopSince = 0;
            return;
        }
        if (!_desktopSince) _desktopSince = at;
        if (at >= showAfter && at - _desktopSince >= SettleSeconds * USEC_PER_SEC) [self showChart];
        return;
    }
    const bool visible = consoleUser() && fullHD(_window, _window.screen) &&
                         (_window.occlusionState & NSWindowOcclusionStateVisible);
    if (!_timeoutUs) {
        // Finder may be alive while loginwindow still covers the new space.
        // Start on an already visible full-size layer, after the handoff.
        if (!visible) _visibleSince = 0;
        else if (!_visibleSince) _visibleSince = at;
        else if (at - _visibleSince >= 2 * USEC_PER_SEC) [self start];
        return;
    }
    if (at >= _timeoutUs) return [self finish:7 reason:"timeout"];
    if (!visible) return [self finish:6 reason:"hidden"];
    if (_report.begin_us && _samples < Samples &&
        at >= _report.begin_us + (_samples + 1) * QCOM_MACOS_MOTION_INTERVAL_US) {
        CALayer *presentation = _strip.presentationLayer;
        int pixels = (int)lround(-presentation.position.x * _window.backingScaleFactor);
        if (!presentation || pixels <= _lastPixels || pixels > Travel)
            return [self finish:7 reason:"stalled"];
        _report.at_us[_samples] = at;
        _report.pixels[_samples] = (uint32_t)pixels;
        _lastPixels = pixels;
        ++_samples;
        event("sample", 0, _window.windowNumber, pixels);
    }
}
@end

int main(int argc, const char *argv[])
{
    unsigned seconds = trialSeconds(argc, argv);
    if (!seconds) {
        event("disabled", 1, 0, 0);
        return 1;
    }
    // Full-resolution export takes the display lock 30 s before reboot.
    uint64_t showAfter = (seconds - LeadSeconds) * (uint64_t)USEC_PER_SEC;
    alarm(seconds);
    @autoreleasepool {
        @try {
            [NSApplication sharedApplication];
            if (![NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory]) {
                event("app", 2, 0, 0);
                return 2;
            }
            [NSTimer scheduledTimerWithTimeInterval:1 target:[QcomMacosMotion new] selector:@selector(poll:)
                                           userInfo:@(showAfter) repeats:YES];
            [NSApp run];
        } @catch (NSException *exception) {
            event("exception", 8, 0, 0);
            return 8;
        }
    }
    return 9;
}
